// WorldApp M1 receive-side batch test (M1 upper-layer wiring batch 2b-ii; bare-retirement batch revision):
// Contract intent family 924-928 over real TCP uplink (client = bare LinkManager active endpoint,
// always via a 932 internal_envelope envelope — dual acceptance of bare 924-928 is retired) →
// envelope unwrap → contract wire decode → legacy frame mirror → acceptance queue → tick-boundary
// execution → deferred 929 reply (correlated by request_id, code 0 = consumed); rejection surfaces
// (field-level invalid silently counted, domain violation / unknown id non-fatal and does not drop
// the link, bare five-family frames silently dropped as no_handler) and the immediate 2101 reply
// for full-cap rejection.
// No GTest; plain asserts with a summary in main.
#include "world_app/world_app.hpp"
#include "cell_host.hpp"
#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/linktrace/envelope.hpp"
#include "apollo/net/linktrace/span_emitter.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"

#include <chrono>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace {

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

namespace link = apollo::net::link;
namespace trace = apollo::net::trace;
namespace wire = apollo::net::wire;
namespace protocol = apollo::protocol;

using world_app::WorldAppConfig;
using world_app::WorldApp;
using world_app::IntentEnvelope;
using apollo::contract::gen::MsgId;

constexpr std::uint16_t id_of(MsgId id) {
    return static_cast<std::uint16_t>(id);
}
constexpr std::uint16_t kAckId = id_of(MsgId::cell_intent_ack);
constexpr std::uint16_t kEvalRequestId = id_of(MsgId::debug_eval_request);
constexpr std::uint16_t kEvalResultId = id_of(MsgId::debug_eval_result);
constexpr std::uint16_t kRolloutRequestId = id_of(MsgId::module_rollout_request);
constexpr std::uint16_t kRolloutReplyId = id_of(MsgId::module_rollout_reply);

const char* kRouteJson = APOLLO_WORLD_APP_CONTRACT_ROUTE_JSON;

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

// 929 ack log (captured by a client dispatcher handler; tests are serial, so pointer injection suffices).
struct AckLog {
    std::mutex mutex;
    std::vector<std::tuple<std::uint64_t, std::int32_t, std::string>> acks;

    void add(std::uint64_t request_id, std::int32_t code, std::string message) {
        std::lock_guard<std::mutex> lock(mutex);
        acks.emplace_back(request_id, code, std::move(message));
    }
    std::size_t size() {
        std::lock_guard<std::mutex> lock(mutex);
        return acks.size();
    }
    bool has(std::uint64_t request_id, std::int32_t code) {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& a : acks) {
            if (std::get<0>(a) == request_id && std::get<1>(a) == code) {
                return true;
            }
        }
        return false;
    }
    bool has_code(std::int32_t code) {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& a : acks) {
            if (std::get<1>(a) == code) {
                return true;
            }
        }
        return false;
    }
    int count_code(std::int32_t code) {
        std::lock_guard<std::mutex> lock(mutex);
        int n = 0;
        for (const auto& a : acks) {
            if (std::get<1>(a) == code) {
                ++n;
            }
        }
        return n;
    }
};

AckLog* g_acks = nullptr;

// 945 eval reply log (scripting-lua §7.1 attach transport contract-surface test).
struct EvalReply {
    std::uint64_t eval_id = 0;
    bool ok = false;
    std::string result;
    std::string error;
};
struct EvalLog {
    std::mutex mutex;
    std::vector<EvalReply> replies;

    void add(std::uint64_t eval_id, bool ok, std::string result, std::string error) {
        std::lock_guard<std::mutex> lock(mutex);
        replies.push_back({eval_id, ok, std::move(result), std::move(error)});
    }
    bool find(std::uint64_t eval_id, EvalReply& out) {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& r : replies) {
            if (r.eval_id == eval_id) {
                out = r;
                return true;
            }
        }
        return false;
    }
    std::size_t size() {
        std::lock_guard<std::mutex> lock(mutex);
        return replies.size();
    }
};

EvalLog* g_evals = nullptr;

// 953 module rollout reply log (P4 code-only update batch contract-surface test; correlated by request_id).
struct RolloutReply {
    std::uint64_t request_id = 0;
    bool ok = false;
    std::int32_t state = 0;
    std::uint64_t faults = 0;
    std::uint64_t version = 0;
    std::string detail;
};
struct RolloutLog {
    std::mutex mutex;
    std::vector<RolloutReply> replies;

    void add(RolloutReply r) {
        std::lock_guard<std::mutex> lock(mutex);
        replies.push_back(std::move(r));
    }
    bool find(std::uint64_t request_id, RolloutReply& out) {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& r : replies) {
            if (r.request_id == request_id) {
                out = r;
                return true;
            }
        }
        return false;
    }
};

RolloutLog* g_rollouts = nullptr;

// Module sources (same pattern as the module_rollout unit tests: healthy / always-throws-onTick variants).
const char* kModuleGood =
    "return { onTick = function() end, smoke = function() return true end }";
const char* kModuleBad =
    "return { onTick = function() error('boom') end, smoke = function() return true end }";

// Client side (gateway projection): a LinkManager active endpoint dials the WorldApp M1 port using
// the same route table (same schema_hash → handshake route_version matches).
struct ClientEnd {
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
        mc.self_name = "gateway";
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
        dispatcher.set_handler(kAckId, [](std::uint16_t, const std::uint8_t* data,
                                          std::size_t size) {
            std::vector<wire::FieldValue> fields;
            if (wire::decode_payload(kAckId, data, size, fields) && fields.size() == 3
                && g_acks != nullptr) {
                g_acks->add(static_cast<std::uint64_t>(fields[0].integer),
                            static_cast<std::int32_t>(fields[1].integer), fields[2].text);
            }
        });
        dispatcher.set_handler(kEvalResultId, [](std::uint16_t, const std::uint8_t* data,
                                                 std::size_t size) {
            std::vector<wire::FieldValue> fields;
            if (wire::decode_payload(kEvalResultId, data, size, fields) && fields.size() == 4
                && g_evals != nullptr) {
                g_evals->add(static_cast<std::uint64_t>(fields[0].integer),
                             fields[1].integer != 0, fields[2].text, fields[3].text);
            }
        });
        dispatcher.set_handler(kRolloutReplyId,
                               [](std::uint16_t, const std::uint8_t* data,
                                  std::size_t size) {
                                   std::vector<wire::FieldValue> fields;
                                   if (wire::decode_payload(kRolloutReplyId, data, size,
                                                            fields)
                                       && fields.size() == 7 && g_rollouts != nullptr) {
                                       RolloutReply r;
                                       r.request_id =
                                           static_cast<std::uint64_t>(fields[0].integer);
                                       r.ok = fields[2].integer != 0;
                                       r.state =
                                           static_cast<std::int32_t>(fields[3].integer);
                                       r.faults =
                                           static_cast<std::uint64_t>(fields[4].integer);
                                       r.version =
                                           static_cast<std::uint64_t>(fields[5].integer);
                                       r.detail = fields[6].text;
                                       g_rollouts->add(std::move(r));
                                   }
                               });
        return true;
    }

    void pump() { manager->pump(now_ms()); }

    link::InterServerLink* cell_link() { return manager->link("world"); }
};

// Client pump-and-wait (the server self-pumps via the WorldApp gameThread; the client is pumped by this test thread).
bool pump_until(ClientEnd& client, const std::function<bool()>& cond, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        client.pump();
        if (cond()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    client.pump();
    return cond();
}

// Bare-frame send (after the bare-retirement batch used only by the retirement probe: legitimate
// uplinks always go through an envelope — see send_wrapped_intent_fields; bare five-family frames
// should be silently dropped as no_handler).
bool send_intent(ClientEnd& client, std::uint16_t id, std::vector<wire::FieldValue> fields) {
    std::vector<std::uint8_t> payload;
    if (!wire::encode_payload(id, fields, payload)) {
        return false;
    }
    // InterServerLink::send wraps its own u16 id envelope — pass the raw payload, do not wrap again
    return client.cell_link()->send(id, payload.data(), payload.size(),
                                    link::SendClass::kReliable)
        == link::SendCode::kAccepted;
}

// 944 debug_eval_request bare-frame uplink (§7.1 attach transport: eval is not an intent family,
// so it does not use a 932 envelope — WorldApp always registers it as a bare frame).
bool send_debug_eval(ClientEnd& client, std::uint64_t eval_id, std::uint64_t scene_id,
                     const std::string& source) {
    std::vector<wire::FieldValue> f(3);
    f[0].integer = static_cast<std::int64_t>(eval_id);
    f[1].integer = static_cast<std::int64_t>(scene_id);
    f[2].text = source;
    std::vector<std::uint8_t> payload;
    if (!wire::encode_payload(kEvalRequestId, f, payload)) {
        return false;
    }
    return client.cell_link()->send(kEvalRequestId, payload.data(), payload.size(),
                                    link::SendClass::kReliable)
        == link::SendCode::kAccepted;
}

// 952 module_rollout_request bare-frame uplink (P4 code-only update batch; the acceptance point replies synchronously with 953).
bool send_module_rollout(ClientEnd& client, std::uint64_t request_id, std::int32_t op,
                         const std::string& name, std::uint64_t version,
                         const std::string& deps, const std::string& source,
                         std::uint64_t observe_ticks, std::uint64_t fault_threshold) {
    std::vector<wire::FieldValue> f(8);
    f[0].integer = static_cast<std::int64_t>(request_id);
    f[1].integer = op;
    f[2].text = name;
    f[3].integer = static_cast<std::int64_t>(version);
    f[4].text = deps;
    f[5].text = source;
    f[6].integer = static_cast<std::int64_t>(observe_ticks);
    f[7].integer = static_cast<std::int64_t>(fault_threshold);
    std::vector<std::uint8_t> payload;
    if (!wire::encode_payload(kRolloutRequestId, f, payload)) {
        return false;
    }
    return client.cell_link()->send(kRolloutRequestId, payload.data(), payload.size(),
                                    link::SendClass::kReliable)
        == link::SendCode::kAccepted;
}

// 932 internal_envelope uplink (trace subset carrier, P3-3 semantic-layer batch): pack produces
// the field payload (the u16 envelope is wrapped by send).
bool send_wrapped_intent(ClientEnd& client, const trace::EnvelopeFields& env) {
    std::vector<std::uint8_t> packed;
    if (!trace::pack_envelope(env, packed)) {
        return false;
    }
    return client.cell_link()->send(id_of(MsgId::internal_envelope), packed.data(),
                                    packed.size(), link::SendClass::kReliable)
        == link::SendCode::kAccepted;
}

// Generic envelope uplink form (bare-retirement batch): inner id + contract fields are always
// wrapped in 932 — mirroring the gateway m1_egress sender semantics (EnvelopeKind::EntityMethodCall
// + inner u16 LE id + contract payload); unsampled (sampled defaults to false) = zero span-emission
// interference.
bool send_wrapped_intent_fields(ClientEnd& client, std::uint16_t inner_id,
                                std::uint64_t request_id,
                                std::vector<wire::FieldValue> fields) {
    trace::EnvelopeFields env{};
    env.message_type = trace::EnvelopeKind::EntityMethodCall;
    env.request_id = request_id;
    env.source_app = "gateway";
    env.target_app = "world";
    env.payload = wire::append_envelope(inner_id, [&] {
        std::vector<std::uint8_t> p;
        (void)wire::encode_payload(inner_id, fields, p);
        return p;
    }());
    return send_wrapped_intent(client, env);
}

std::vector<wire::FieldValue> base_fields(std::uint64_t request_id, std::uint64_t session_id) {
    std::vector<wire::FieldValue> f(2);
    f[0].integer = static_cast<std::int64_t>(request_id);
    f[1].integer = static_cast<std::int64_t>(session_id);
    return f;
}

wire::FieldValue i64(std::int64_t v) {
    wire::FieldValue f;
    f.integer = v;
    return f;
}

wire::FieldValue f32(float v) {
    wire::FieldValue f;
    f.real = v;
    return f;
}

// Server: tick rate as needed; m1Port 0 = kernel-assigned (query listenPort for the actual port).
struct ServerEnd {
    WorldAppConfig config;
    std::unique_ptr<WorldApp> server;
    std::unique_ptr<cell_test::CellHost> cell;

    bool start(int tick_rate_ms, bool host_simulation = true) {
        config.tickRateMs = tick_rate_ms;
        config.m1Port = 0;
        config.m1RouteJson = kRouteJson;
        try {
            server = std::make_unique<WorldApp>(config);
            server->start();
        } catch (const std::exception& e) {
            std::cout << "  server start failed: " << e.what() << std::endl;
            return false;
        }
        if (host_simulation) {
            // Slice 3: the simulation executor is independent — CellHost registers with the World,
            // and management commands/intents are reverse-forwarded over the registered connection
            // (WorldApp carries only the management plane).
            cell = std::make_unique<cell_test::CellHost>();
            cell->config = config;
            if (!cell->start(server->m1Link().listenPort(), 21, 0,
                             &server->m1Link())) {
                std::cout << "  cell host start failed" << std::endl;
                return false;
            }
            cell->set_world_link(&server->m1Link());
            cell->pump_until_registered();
            if (!cell->registered()) {
                std::cout << "  cell not registered with world" << std::endl;
                return false;
            }
        }
        return server->m1Link().listenPort() != 0;
    }
    void stop() {
        if (cell) {
            cell->stop();
            cell.reset();
        }
        if (server) {
            server->stop();
            server.reset();
        }
    }
};

// ---------- Factory smoke (both platforms) ----------

bool test_factory_smoke() {
    std::cout << "Running: test_factory_smoke..." << std::endl;
    auto server = world_app::makeM1LinkServer(world_app::M1LinkConfig{}, [](IntentEnvelope) {});
    TEST_ASSERT(server != nullptr, "factory non-null");
    TEST_ASSERT(!server->gatewayConnected(), "seam default disconnected");
#if !defined(_WIN32)
    // POSIX: an empty route path makes assembly failure explicit (no implicit fallback)
    TEST_ASSERT(!server->start(), "empty route json rejected at assembly");
#endif
    std::cout << "  PASSED" << std::endl;
    return true;
}

#if !defined(_WIN32)

// ---------- Full intent-family e2e: uplink → mirror → execute → deferred ack ----------

bool test_intent_family_deferred_ack() {
    std::cout << "Running: test_intent_family_deferred_ack..." << std::endl;
    AckLog acks;
    g_acks = &acks;

    ServerEnd s;
    TEST_ASSERT(s.start(50), "server started");
    ClientEnd c;
    TEST_ASSERT(c.start(s.server->m1Link().listenPort()), "client endpoint added");

    // Handshake complete (client kUp + server sees the connection)
    TEST_ASSERT(pump_until(c, [&] {
        return c.cell_link()->state() == link::LinkState::kUp
            && s.server->m1Link().gatewayConnected();
    }, 10000), "handshake complete");

    // One intent per family (always via a 932 envelope, field order = contract table order);
    // execution semantics must not crash + all deferred acks delivered
    auto create = base_fields(1, 77);
    create.push_back(i64(1001));  // entity_id
    create.push_back(i64(1));     // entity_type PLAYER
    create.push_back(i64(1));     // space_id
    create.push_back(f32(1.0f));  // pos
    create.push_back(f32(2.0f));
    create.push_back(f32(3.0f));
    TEST_ASSERT(send_wrapped_intent_fields(c, id_of(MsgId::cell_create_entity), 1,
                                           std::move(create)),
                "create sent");

    auto destroy = base_fields(2, 77);
    destroy.push_back(i64(1001));  // entity_id
    TEST_ASSERT(send_wrapped_intent_fields(c, id_of(MsgId::cell_destroy_entity), 2,
                                           std::move(destroy)),
                "destroy sent");

    auto move = base_fields(3, 77);
    move.push_back(i64(999));      // entity_id (unknown entity = no-op in handler, no error reply)
    move.push_back(f32(1.0f));     // old pos
    move.push_back(f32(2.0f));
    move.push_back(f32(3.0f));
    move.push_back(f32(4.0f));     // new pos
    move.push_back(f32(5.0f));
    move.push_back(f32(6.0f));
    TEST_ASSERT(send_wrapped_intent_fields(c, id_of(MsgId::cell_entity_move), 3,
                                           std::move(move)),
                "move sent");

    auto border = base_fields(4, 77);
    border.push_back(i64(999));    // entity_id
    border.push_back(i64(1));      // from_space
    border.push_back(i64(1));      // to_space (same scene = no-op surface, no routing transfer)
    border.push_back(f32(7.0f));   // pos
    border.push_back(f32(8.0f));
    border.push_back(f32(9.0f));
    TEST_ASSERT(send_wrapped_intent_fields(c, id_of(MsgId::cell_cross_border), 4,
                                           std::move(border)),
                "border sent");

    auto skill = base_fields(5, 77);
    skill.push_back(i64(1001));    // caster_id
    skill.push_back(i64(1002));    // target_id (not present = no settlement)
    skill.push_back(i64(7));       // skill_id int32
    skill.push_back(f32(1.0f));    // caster pos
    skill.push_back(f32(2.0f));
    skill.push_back(f32(3.0f));
    skill.push_back(f32(4.0f));    // target pos
    skill.push_back(f32(5.0f));
    skill.push_back(f32(6.0f));
    TEST_ASSERT(send_wrapped_intent_fields(c, id_of(MsgId::cell_skill_cast), 5,
                                           std::move(skill)),
                "skill sent");

    // Deferred acks: each of the five intents replies with code 0 (execution happens at a tick
    // boundary, including coming online on the next tick)
    const bool all_acked = pump_until(c, [&] {
        return acks.size() >= 5 && acks.has(1, 0) && acks.has(2, 0) && acks.has(3, 0)
            && acks.has(4, 0) && acks.has(5, 0);
    }, 15000);
    if (!all_acked) {
        std::cout << "  DEBUG: acks=" << acks.size()
                  << " received=" << s.server->m1Link().receivedIntents()
                  << " rejected=" << s.server->m1Link().rejectedFrames()
                  << " link=" << static_cast<int>(c.cell_link()->state())
                  << " gw=" << s.server->m1Link().gatewayConnected() << std::endl;
    }
    TEST_ASSERT(all_acked, "five deferred acks received");

    TEST_ASSERT(s.server->m1Link().receivedIntents() == 5, "five intents received");
    TEST_ASSERT(s.server->m1Link().rejectedFrames() == 0, "no rejects on valid stream");
    TEST_ASSERT(c.cell_link()->state() == link::LinkState::kUp, "link still up");

    s.stop();
    c.manager.reset();
    g_acks = nullptr;
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- Field-level invalid: rejection counted, no ack, link stays up ----------

bool test_malformed_intent_rejected() {
    std::cout << "Running: test_malformed_intent_rejected..." << std::endl;
    AckLog acks;
    g_acks = &acks;

    ServerEnd s;
    TEST_ASSERT(s.start(50), "server started");
    ClientEnd c;
    TEST_ASSERT(c.start(s.server->m1Link().listenPort()), "client endpoint added");
    TEST_ASSERT(pump_until(c, [&] {
        return c.cell_link()->state() == link::LinkState::kUp
            && s.server->m1Link().gatewayConnected();
    }, 10000), "handshake complete");

    // Valid envelope, truncated inner 924 payload (request_id needs 8B, only 3B given) →
    // inner field-level decode failure (bare-retirement batch: the same rejection semantics moved
    // from bare frames into the envelope inner layer)
    trace::EnvelopeFields env{};
    env.message_type = trace::EnvelopeKind::EntityMethodCall;
    env.request_id = 70;
    env.source_app = "gateway";
    env.target_app = "world";
    const std::vector<std::uint8_t> truncated{0x01, 0x02, 0x03};
    env.payload = wire::append_envelope(id_of(MsgId::cell_create_entity), truncated);
    TEST_ASSERT(send_wrapped_intent(c, env), "truncated inner sent");

    // No-ack surface (decode failure drops the frame, producing no 929); the link is not dropped for a field error
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(600);
    while (std::chrono::steady_clock::now() < deadline) {
        c.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    TEST_ASSERT(acks.size() == 0, "no ack for malformed intent");
    TEST_ASSERT(s.server->m1Link().receivedIntents() == 0, "no intent delivered");
    TEST_ASSERT(s.server->m1Link().rejectedFrames() == 1, "one reject counted");
    TEST_ASSERT(c.cell_link()->state() == link::LinkState::kUp, "link survives field error");

    s.stop();
    c.manager.reset();
    g_acks = nullptr;
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- Retirement of dual acceptance for bare 924-928 (P3-3 handover leftover ②) ----------
//
// Evidence the consumer surface is at zero: the sole production sender is gateway m1_egress, which
// has always wrapped a 932 envelope since 5bdca27f (no bare senders in sdk/scripts/examples).
// After retirement bare five-family frames have no dispatcher handler → silent drop as no_handler:
// not accepted, no ack, link stays up, and not counted as a handler rejection.

bool test_bare_intent_family_retired() {
    std::cout << "Running: test_bare_intent_family_retired..." << std::endl;
    AckLog acks;
    g_acks = &acks;

    ServerEnd s;
    TEST_ASSERT(s.start(50), "server started");
    ClientEnd c;
    TEST_ASSERT(c.start(s.server->m1Link().listenPort()), "client endpoint added");
    TEST_ASSERT(pump_until(c, [&] {
        return c.cell_link()->state() == link::LinkState::kUp
            && s.server->m1Link().gatewayConnected();
    }, 10000), "handshake complete");

    // Well-formed bare create (field order = contract table order; if dual acceptance returns, this assertion fails)
    auto create = base_fields(90, 77);
    create.push_back(i64(1001));  // entity_id
    create.push_back(i64(1));     // entity_type PLAYER
    create.push_back(i64(1));     // space_id
    create.push_back(f32(1.0f));
    create.push_back(f32(2.0f));
    create.push_back(f32(3.0f));
    TEST_ASSERT(send_intent(c, id_of(MsgId::cell_create_entity), create),
                "bare frame accepted at link level");

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(600);
    while (std::chrono::steady_clock::now() < deadline) {
        c.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    TEST_ASSERT(acks.size() == 0, "no ack for bare frame");
    TEST_ASSERT(s.server->m1Link().receivedIntents() == 0, "bare frame not delivered");
    TEST_ASSERT(s.server->m1Link().rejectedFrames() == 0, "no-handler drop is router-level");
    TEST_ASSERT(c.cell_link()->state() == link::LinkState::kUp, "link survives bare frame");

    s.stop();
    c.manager.reset();
    g_acks = nullptr;
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- Domain violation / unknown id: dispatcher rejection, non-fatal, link stays up ----------

bool test_forbidden_and_unknown_ids_silent() {
    std::cout << "Running: test_forbidden_and_unknown_ids_silent..." << std::endl;
    AckLog acks;
    g_acks = &acks;

    ServerEnd s;
    TEST_ASSERT(s.start(50), "server started");
    ClientEnd c;
    TEST_ASSERT(c.start(s.server->m1Link().listenPort()), "client endpoint added");
    TEST_ASSERT(pump_until(c, [&] {
        return c.cell_link()->state() == link::LinkState::kUp
            && s.server->m1Link().gatewayConnected();
    }, 10000), "handshake complete");

    // 201 login_request: in the contract but domain=client (uplink whitelist violation)
    const std::vector<std::uint8_t> junk{0x00};
    TEST_ASSERT(c.cell_link()->send(201, junk, link::SendClass::kReliable)
                    == link::SendCode::kAccepted, "client-domain frame sent");
    // 0xDEAD: out-of-contract id
    TEST_ASSERT(c.cell_link()->send(0xDEAD, junk, link::SendClass::kReliable)
                    == link::SendCode::kAccepted, "unknown-id frame sent");

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(600);
    while (std::chrono::steady_clock::now() < deadline) {
        c.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    TEST_ASSERT(acks.size() == 0, "no ack for out-of-scope frames");
    TEST_ASSERT(s.server->m1Link().receivedIntents() == 0, "no intent delivered");
    TEST_ASSERT(s.server->m1Link().rejectedFrames() == 0, "router-level rejects not handler rejects");
    TEST_ASSERT(c.cell_link()->state() == link::LinkState::kUp, "link survives dispatch rejects");

    s.stop();
    c.manager.reset();
    g_acks = nullptr;
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- Full-cap rejection: batch in one tick > cap → immediate 2101 reply ----------

// ---------- 932 internal_envelope as the sole acceptance surface (P3-3 semantic-layer batch · trace subset
// carrier; the only uplink form after the bare-retirement batch) ----------

bool test_wrapped_envelope_intent() {
    std::cout << "Running: test_wrapped_envelope_intent..." << std::endl;
    AckLog acks;
    g_acks = &acks;

    ServerEnd s;
    TEST_ASSERT(s.start(50), "server started");
    ClientEnd c;
    TEST_ASSERT(c.start(s.server->m1Link().listenPort()), "client endpoint added");

    TEST_ASSERT(pump_until(c, [&] {
        return c.cell_link()->state() == link::LinkState::kUp
            && s.server->m1Link().gatewayConnected();
    }, 10000), "handshake complete");

    // Full envelope form: trace sampling hit + inner create entity (same field order as bare)
    trace::EnvelopeFields env{};
    env.message_type = trace::EnvelopeKind::EntityMethodCall;
    env.request_id = 60;
    env.source_app = "gateway#1";
    env.target_app = "cell#1";
    env.entity_id = 1001;
    env.method_alias = "create";
    env.route_version = 7;
    env.authority_epoch = 3;
    TEST_ASSERT(trace::from_hex("11223344556677889900aabbccddeeff", env.trace.trace_id.data(),
                                16),
                "trace id hex");
    TEST_ASSERT(trace::from_hex("0102030405060708", env.trace.parent_span_id.data(), 8),
                "parent span hex");
    env.trace.sampled = true;

    std::vector<wire::FieldValue> inner = base_fields(60, 88);
    inner.push_back(i64(1001));  // entity_id
    inner.push_back(i64(1));     // entity_type PLAYER
    inner.push_back(i64(1));     // space_id
    inner.push_back(f32(1.0f));
    inner.push_back(f32(2.0f));
    inner.push_back(f32(3.0f));
    env.payload = wire::append_envelope(id_of(MsgId::cell_create_entity),
                                        [&] {
                                            std::vector<std::uint8_t> p;
                                            (void)wire::encode_payload(
                                                id_of(MsgId::cell_create_entity), inner, p);
                                            return p;
                                        }());

    // Span collector (WorldApp span-emission surface: sampling hit + trace-chain correlation)
    std::vector<trace::SpanRecord> spans;
    trace::set_span_sink([&spans](const trace::SpanRecord& record) {
        spans.push_back(record);
    });

    TEST_ASSERT(send_wrapped_intent(c, env), "wrapped intent sent");

    TEST_ASSERT(pump_until(c, [&] { return acks.has(60, 0); }, 15000),
                "wrapped intent acked");

    TEST_ASSERT(s.server->m1Link().receivedIntents() >= 1, "wrapped intent received");
    TEST_ASSERT(s.server->m1Link().rejectedFrames() == 0, "no rejects on wrapped intent");
    TEST_ASSERT(c.cell_link()->state() == link::LinkState::kUp, "link still up");

    // WorldApp span: parent = envelope sender (gateway span id), trace_id on the same chain
    bool cell_span = false;
    for (const auto& record : spans) {
        if (record.name == "world_intent_execute") {
            cell_span = true;
            TEST_ASSERT(record.ctx.trace_id == env.trace.trace_id, "WorldApp span same chain");
            TEST_ASSERT(record.ctx.parent_span_id == env.trace.parent_span_id,
                        "WorldApp span chains under gateway span");
            TEST_ASSERT(record.start_ms <= record.end_ms, "WorldApp span timing ordered");
        }
    }
    TEST_ASSERT(cell_span, "WorldApp span emitted for sampled intent");
    trace::set_span_sink(nullptr);

    s.stop();
    c.manager.reset();
    g_acks = nullptr;
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_wrapped_non_intent_inner_rejected() {
    std::cout << "Running: test_wrapped_non_intent_inner_rejected..." << std::endl;
    AckLog acks;
    g_acks = &acks;

    ServerEnd s;
    TEST_ASSERT(s.start(50), "server started");
    ClientEnd c;
    TEST_ASSERT(c.start(s.server->m1Link().listenPort()), "client endpoint added");

    TEST_ASSERT(pump_until(c, [&] {
        return c.cell_link()->state() == link::LinkState::kUp
            && s.server->m1Link().gatewayConnected();
    }, 10000), "handshake complete");

    // Inner layer = non-intent family (931 metrics_snapshot): envelope form valid, but the inner
    // message is not wired into this receive surface → rejection counted, no ack, link stays up
    trace::EnvelopeFields env{};
    env.message_type = trace::EnvelopeKind::RouteControl;
    env.request_id = 61;
    env.source_app = "gateway#1";
    const std::uint16_t inner_id = id_of(MsgId::metrics_snapshot);
    env.payload = wire::append_envelope(inner_id, [&] {
        std::vector<wire::FieldValue> f(2);
        f[0].text = "gateway#1";
        f[1].text = "x";
        std::vector<std::uint8_t> p;
        (void)wire::encode_payload(inner_id, f, p);
        return p;
    }());

    const auto rejected_before = s.server->m1Link().rejectedFrames();
    TEST_ASSERT(send_wrapped_intent(c, env), "wrapped non-intent sent");
    TEST_ASSERT(pump_until(c, [&] {
        return s.server->m1Link().rejectedFrames() > rejected_before;
    }, 15000), "non-intent inner counted as reject");

    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    c.pump();
    TEST_ASSERT(!acks.has(61, 0) && !acks.has(61, 1) && !acks.has(61, 2),
                "no ack for rejected inner");
    TEST_ASSERT(c.cell_link()->state() == link::LinkState::kUp, "reject is not fatal");

    s.stop();
    c.manager.reset();
    g_acks = nullptr;
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_queue_full_backpressure_ack() {
    std::cout << "Running: test_queue_full_backpressure_ack..." << std::endl;
    AckLog acks;
    g_acks = &acks;

    ServerEnd s;
    // Slow tick (1s): the whole batch arrives in one tick (a single pump drains the read side) →
    // deterministic full-cap rejection; if a tick occasionally splits (write/read overlap), this
    // round is fully accepted and the retry round presses again (at most 4 rounds).
    TEST_ASSERT(s.start(1000), "server started");
    ClientEnd c;
    TEST_ASSERT(c.start(s.server->m1Link().listenPort()), "client endpoint added");
    TEST_ASSERT(pump_until(c, [&] {
        return c.cell_link()->state() == link::LinkState::kUp
            && s.server->m1Link().gatewayConnected();
    }, 10000), "handshake complete");
    // First-tick settle: the empty-queue drain is done, so the burst window is clean
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    c.pump();

    constexpr int kBurst = 2560;  // 2.5× cap（1024）
    bool rejected = false;
    for (int round = 0; round < 4 && !rejected; ++round) {
        const auto base_req = static_cast<std::uint64_t>(100000 + round * 100000);
        // Enqueue the whole burst locally (Reliable queue below the 4MiB watermark), then flush
        // the wire in one tick (always via envelopes)
        for (int i = 0; i < kBurst; ++i) {
            auto f = base_fields(base_req + static_cast<std::uint64_t>(i),
                                 static_cast<std::uint64_t>(500 + i));
            f.push_back(i64(7000 + i));  // entity_id
            f.push_back(i64(3));         // entity_type MONSTER
            f.push_back(i64(1));         // space_id
            f.push_back(f32(0.0f));
            f.push_back(f32(0.0f));
            f.push_back(f32(0.0f));
            TEST_ASSERT(send_wrapped_intent_fields(c, id_of(MsgId::cell_create_entity),
                                                   base_req + static_cast<std::uint64_t>(i),
                                                   std::move(f)),
                        "burst intent enqueued");
        }
        c.pump();

        // All acks returned (accept 0 + reject 2101; exactly once = exactly one link projection)
        TEST_ASSERT(pump_until(c, [&] { return acks.size() >= static_cast<std::size_t>(kBurst); },
                               20000),
                    "all burst acks returned");
        rejected = acks.count_code(world_app::kIntentAckBackpressure) > 0;
    }
    if (!rejected) {
        // Backstop wait for late acks (2101 is an immediate acceptance-point reply, normally within one tick)
        pump_until(c, [&] { return acks.count_code(world_app::kIntentAckBackpressure) > 0; }, 5000);
        rejected = acks.count_code(world_app::kIntentAckBackpressure) > 0;
    }

    TEST_ASSERT(rejected, "at least one 2101 backpressure ack across rounds");
    TEST_ASSERT(s.server->m1Link().receivedIntents() > 0, "accepted intents delivered");
    TEST_ASSERT(c.cell_link()->state() == link::LinkState::kUp, "link survives overflow");

    const auto accepted = s.server->m1Link().receivedIntents();
    const auto rejected_acks = acks.count_code(world_app::kIntentAckBackpressure);
    s.stop();
    c.manager.reset();
    g_acks = nullptr;
    std::cout << "  PASSED (accepted=" << accepted
              << " rejected_acks=" << rejected_acks << ")" << std::endl;
    return true;
}

// ---------- §7.1 attach transport (944/945 debug eval contract surface) ----------

// End-to-end: 944 bare-frame uplink → WorldApp acceptance (default scene location + enqueue) →
// execution at the fixed debug point on the first Scene tick → 945 reply (correlated by eval_id,
// contract field order ok/result/error).
bool test_debug_eval_roundtrip() {
    std::cout << "Running: test_debug_eval_roundtrip..." << std::endl;
    EvalLog evals;
    g_evals = &evals;
    ServerEnd s;
    TEST_ASSERT(s.start(10), "server started");
    ClientEnd c;
    TEST_ASSERT(c.start(s.server->m1Link().listenPort()), "client dialed");
    TEST_ASSERT(pump_until(c, [&] {
                    return c.cell_link()->state() == link::LinkState::kUp;
                }, 5000), "link up");

    TEST_ASSERT(send_debug_eval(c, 77, 0, "1+1"), "eval request sent");
    EvalReply r;
    TEST_ASSERT(pump_until(c, [&] { return evals.find(77, r); }, 5000),
                "eval reply arrived");
    TEST_ASSERT(r.ok, "eval ok");
    TEST_ASSERT(r.result == "2", "eval result value");
    TEST_ASSERT(r.error.empty(), "no error field on success");

    s.stop();
    c.manager.reset();
    g_evals = nullptr;
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Rejection surface: unknown scene = immediate ok=0 reply (non-empty error text); eval_id 0 =
// silent due to a missing correlation key (0 is reserved — not even a reply is sent, same pattern as
// sendM1Ack with request_id=0).
bool test_debug_eval_reject_face() {
    std::cout << "Running: test_debug_eval_reject_face..." << std::endl;
    EvalLog evals;
    g_evals = &evals;
    ServerEnd s;
    TEST_ASSERT(s.start(10), "server started");
    ClientEnd c;
    TEST_ASSERT(c.start(s.server->m1Link().listenPort()), "client dialed");
    TEST_ASSERT(pump_until(c, [&] {
                    return c.cell_link()->state() == link::LinkState::kUp;
                }, 5000), "link up");

    // Unknown scene: immediate 945 with ok=0 + error text
    TEST_ASSERT(send_debug_eval(c, 78, 9999, "1"), "unknown scene request sent");
    EvalReply r;
    TEST_ASSERT(pump_until(c, [&] { return evals.find(78, r); }, 5000),
                "reject reply arrived");
    TEST_ASSERT(!r.ok, "unknown scene not ok");
    TEST_ASSERT(!r.error.empty(), "reject carries error text");
    TEST_ASSERT(r.result.empty(), "no result field on failure");

    // eval_id 0: silence (no reply at all after several ticks)
    TEST_ASSERT(send_debug_eval(c, 0, 0, "1"), "zero id request sent");
    const auto before = evals.size();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    pump_until(c, [] { return false; }, 50);  // final-tick wrap-up (predicate always false)
    TEST_ASSERT(evals.size() == before, "zero eval_id stays silent");

    s.stop();
    c.manager.reset();
    g_evals = nullptr;
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Failure surface + host liveness: a source that errors at runtime → ok=0 + raw Lua error text
// (the eval_debug failure surface projects the error text into result per contract); the host keeps
// serving after failure (later evals get normal replies).
bool test_debug_eval_failure_surface() {
    std::cout << "Running: test_debug_eval_failure_surface..." << std::endl;
    EvalLog evals;
    g_evals = &evals;
    ServerEnd s;
    TEST_ASSERT(s.start(10), "server started");
    ClientEnd c;
    TEST_ASSERT(c.start(s.server->m1Link().listenPort()), "client dialed");
    TEST_ASSERT(pump_until(c, [&] {
                    return c.cell_link()->state() == link::LinkState::kUp;
                }, 5000), "link up");

    TEST_ASSERT(send_debug_eval(c, 79, 0, "error('boom')"), "failing request sent");
    EvalReply bad;
    TEST_ASSERT(pump_until(c, [&] { return evals.find(79, bad); }, 5000),
                "failing eval reply arrived");
    TEST_ASSERT(!bad.ok, "failing eval not ok");
    TEST_ASSERT(bad.error.find("boom") != std::string::npos,
                "error carries lua error text");

    // Host still serving (failure does not interrupt: later evals reply normally)
    TEST_ASSERT(send_debug_eval(c, 80, 0, "'alive'"), "follow-up request sent");
    EvalReply after;
    TEST_ASSERT(pump_until(c, [&] { return evals.find(80, after); }, 5000),
                "follow-up reply arrived");
    TEST_ASSERT(after.ok && after.result == "alive", "host still serving");
    TEST_ASSERT(s.server->isRunning(), "cell alive after eval failure");

    s.stop();
    c.manager.reset();
    g_evals = nullptr;
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Production world (no registered cell): intents are not silently dropped at the acceptance
// point — the M1 surface replies 2001 (immediate not-accepted ack, ADR-017 "full-cap rejection /
// immediate not-accepted reply"), the same pattern as onM1DebugEval explicitly replying
// "simulation not hosted" when no simulation host exists.
bool test_intent_no_simulation_hosted_ack() {
    std::cout << "Running: test_intent_no_simulation_hosted_ack..." << std::endl;
    AckLog acks;
    g_acks = &acks;

    ServerEnd s;
    TEST_ASSERT(s.start(10, false), "server started without a registered cell");
    ClientEnd c;
    TEST_ASSERT(c.start(s.server->m1Link().listenPort()), "client dialed");
    TEST_ASSERT(pump_until(c, [&] {
                    return c.cell_link()->state() == link::LinkState::kUp
                        && s.server->m1Link().gatewayConnected();
                }, 10000), "link up");

    auto f = base_fields(9001, 88);
    f.push_back(i64(2001));  // entity_id
    f.push_back(i64(1));     // entity_type PLAYER
    f.push_back(i64(1));     // space_id
    f.push_back(f32(0.0f));
    f.push_back(f32(0.0f));
    f.push_back(f32(0.0f));
    TEST_ASSERT(send_wrapped_intent_fields(c, id_of(MsgId::cell_create_entity), 9001,
                                           std::move(f)),
                "intent sent");

    TEST_ASSERT(pump_until(c, [&] { return acks.has(9001, world_app::kIntentAckInternal); },
                           5000),
                "2001 not-hosted ack arrived");
    TEST_ASSERT(acks.size() == 1, "exactly one ack for dropped intent");
    TEST_ASSERT(s.server->m1Link().receivedIntents() == 1, "intent counted at receive");
    TEST_ASSERT(c.cell_link()->state() == link::LinkState::kUp, "link survives drop");

    s.stop();
    c.manager.reset();
    g_acks = nullptr;
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Slice 2 in-flight correlation-ledger cleanup: on cell disconnect (peer-down), clear the entry
// and reply "cell link lost"; if the cell is alive but does not reply within cellExpiryMs, clear
// the entry and reply "eval reply timeout". Both paths verify that later evals are no longer
// blocked by stale entries occupying backlog quota.
bool test_cell_reply_account_cleanup() {
    std::cout << "Running: test_cell_reply_account_cleanup..." << std::endl;
    EvalLog evals;
    g_evals = &evals;

    // Path 1: cell disconnect → clear ledger + explicit "cell link lost" reply + quota release.
    ServerEnd s;
    s.config.cellExpiryMs = 5000;
    TEST_ASSERT(s.start(10, true), "server started with cell");
    ClientEnd c;
    TEST_ASSERT(c.start(s.server->m1Link().listenPort()), "client dialed");
    TEST_ASSERT(pump_until(c, [&] {
                    return c.cell_link()->state() == link::LinkState::kUp
                        && s.server->m1Link().gatewayConnected();
                }, 10000), "link up");

    TEST_ASSERT(send_debug_eval(c, 8801, 0, "1+1"), "eval request sent");
    s.cell->stop();
    TEST_ASSERT(pump_until(c, [&] {
                    EvalReply r;
                    return evals.find(8801, r) && !r.ok && r.error == "cell link lost";
                }, 5000), "cell link lost reply arrived");

    // A new cell after the disconnect (re-registered) → eval is not blocked by stale entries.
    auto new_cell = std::make_unique<cell_test::CellHost>();
    new_cell->config = s.config;
    TEST_ASSERT(new_cell->start(s.server->m1Link().listenPort(), 22, 0,
                                &s.server->m1Link()), "new cell started");
    new_cell->set_world_link(&s.server->m1Link());
    new_cell->pump_until_registered();
    TEST_ASSERT(new_cell->registered(), "new cell registered");
    TEST_ASSERT(send_debug_eval(c, 8802, 0, "1+1"), "post-crash eval sent");
    TEST_ASSERT(pump_until(c, [&] {
                    EvalReply r;
                    return evals.find(8802, r) && r.ok;
                }, 5000), "post-crash eval served");
    new_cell->stop();

    s.stop();
    c.manager.reset();
    evals.replies.clear();

    // Path 2: cell alive but no reply past cellExpiryMs → clear ledger + explicit "eval reply
    // timeout" reply. Note: the cell's eval listener does not reply (overridden with an empty
    // function) — the sweep past the window is the backstop surface.
    ServerEnd s2;
    s2.config.cellExpiryMs = 100;
    TEST_ASSERT(s2.start(10, true), "server2 started with cell");
    s2.cell->client().set_debug_eval_listener([](const auto&) {});
    TEST_ASSERT(s2.cell->registered(), "cell2 registered");
    ClientEnd c2;
    TEST_ASSERT(c2.start(s2.server->m1Link().listenPort()), "client2 dialed");
    TEST_ASSERT(pump_until(c2, [&] {
                    return c2.cell_link()->state() == link::LinkState::kUp
                        && s2.server->m1Link().gatewayConnected();
                }, 10000), "link2 up");

    TEST_ASSERT(send_debug_eval(c2, 8901, 0, "1+1"), "eval2 request sent");
    TEST_ASSERT(pump_until(c2, [&] {
                    EvalReply r;
                    return evals.find(8901, r) && !r.ok
                        && r.error == "eval reply timeout";
                }, 5000), "eval reply timeout arrived");

    s2.stop();
    c2.manager.reset();
    g_evals = nullptr;
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- P4 code-only update batch (952/953 module rollout contract surface) ----------

// Poll status until the expected state (aggregated control-plane observation; one send per tick,
// request_id assigned monotonically).
std::uint64_t g_rollout_status_id = 5000;
bool rollout_status_until(ClientEnd& c, RolloutLog& log, const std::string& name,
                          std::uint64_t version, std::int32_t want_state,
                          RolloutReply& out, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        const std::uint64_t id = g_rollout_status_id++;
        if (!send_module_rollout(c, id, 4, name, version, "", "", 0, 0)) {
            return false;
        }
        if (pump_until(c, [&] { return log.find(id, out); }, 300)
            && out.state == want_state) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

// End-to-end: prepare (kCanaryPending, inactive) → commit (kObserving, version active) →
// observation window self-drives (gameLoop onTick + window-full judgment) → kPromoted; terminal
// phase discipline (rollback op rejected under kPromoted).
bool test_module_rollout_happy_path() {
    std::cout << "Running: test_module_rollout_happy_path..." << std::endl;
    RolloutLog rollouts;
    g_rollouts = &rollouts;
    ServerEnd s;
    TEST_ASSERT(s.start(10), "server started");
    ClientEnd c;
    TEST_ASSERT(c.start(s.server->m1Link().listenPort()), "client dialed");
    TEST_ASSERT(pump_until(c, [&] {
                    return c.cell_link()->state() == link::LinkState::kUp;
                }, 5000), "link up");

    // prepare: acceptance immediately yields kCanaryPending (staging sandbox — runtime inactive, version 0)
    TEST_ASSERT(send_module_rollout(c, 101, 1, "greet", 7, "", kModuleGood, 5, 0),
                "prepare sent");
    RolloutReply r;
    TEST_ASSERT(pump_until(c, [&] { return rollouts.find(101, r); }, 5000),
                "prepare reply arrived");
    TEST_ASSERT(r.ok, "prepare ok");
    TEST_ASSERT(r.state == 2, "kCanaryPending after prepare");
    TEST_ASSERT(r.version == 0, "not activated at prepare");

    // commit: a single target world enters the observation window (canary = itself; version activated)
    TEST_ASSERT(send_module_rollout(c, 102, 2, "greet", 7, "", "", 0, 0),
                "commit sent");
    TEST_ASSERT(pump_until(c, [&] { return rollouts.find(102, r); }, 5000),
                "commit reply arrived");
    TEST_ASSERT(r.ok, "commit ok");
    TEST_ASSERT(r.state == 3, "kObserving after commit");
    TEST_ASSERT(r.version == 7, "active version after commit");

    // Observation window self-drives → kPromoted (healthy window with faults=0)
    RolloutReply st;
    TEST_ASSERT(rollout_status_until(c, rollouts, "greet", 7, 6, st, 10000),
                "window promotes");
    TEST_ASSERT(st.version == 7, "promoted version");
    TEST_ASSERT(st.faults == 0, "healthy window zero faults");

    // Phase discipline: rollback op is rejected in the kPromoted terminal state (only meaningful in kRollingBack)
    TEST_ASSERT(send_module_rollout(c, 103, 3, "greet", 7, "", "", 0, 0),
                "rollback op sent");
    TEST_ASSERT(pump_until(c, [&] { return rollouts.find(103, r); }, 5000),
                "rollback reply arrived");
    TEST_ASSERT(!r.ok, "rollback rejected outside kRollingBack");
    TEST_ASSERT(r.state == 6, "state stays promoted");
    TEST_ASSERT(s.server->isRunning(), "world alive after rollout");

    s.stop();
    c.manager.reset();
    g_rollouts = nullptr;
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Fault-rollback e2e: healthy v1 baseline → v2 always throws onTick (fault threshold 0 = early
// failure on first fault) → gameLoop self-drives rollback → kRolledBack with the active version
// restored to v1; the host keeps serving.
bool test_module_rollout_fault_rollback() {
    std::cout << "Running: test_module_rollout_fault_rollback..." << std::endl;
    RolloutLog rollouts;
    g_rollouts = &rollouts;
    ServerEnd s;
    TEST_ASSERT(s.start(10), "server started");
    ClientEnd c;
    TEST_ASSERT(c.start(s.server->m1Link().listenPort()), "client dialed");
    TEST_ASSERT(pump_until(c, [&] {
                    return c.cell_link()->state() == link::LinkState::kUp;
                }, 5000), "link up");

    // Healthy v1 baseline (after promotion it becomes the rollback freeze zone)
    TEST_ASSERT(send_module_rollout(c, 301, 1, "calc", 7, "", kModuleGood, 5, 0),
                "v1 prepare sent");
    RolloutReply r;
    TEST_ASSERT(pump_until(c, [&] { return rollouts.find(301, r); }, 5000),
                "v1 prepare reply arrived");
    TEST_ASSERT(r.ok, "v1 prepare ok");
    TEST_ASSERT(send_module_rollout(c, 302, 2, "calc", 7, "", "", 0, 0),
                "v1 commit sent");
    TEST_ASSERT(pump_until(c, [&] { return rollouts.find(302, r); }, 5000),
                "v1 commit reply arrived");
    TEST_ASSERT(r.ok, "v1 commit ok");
    RolloutReply st;
    TEST_ASSERT(rollout_status_until(c, rollouts, "calc", 7, 6, st, 10000),
                "v1 promoted");

    // Bad v2 module: onTick always throws in the observation window → early-failure self-driven rollback
    TEST_ASSERT(send_module_rollout(c, 401, 1, "calc", 8, "", kModuleBad, 600, 0),
                "v2 prepare sent");
    TEST_ASSERT(pump_until(c, [&] { return rollouts.find(401, r); }, 5000),
                "v2 prepare reply arrived");
    TEST_ASSERT(r.ok, "v2 prepare ok");
    TEST_ASSERT(send_module_rollout(c, 402, 2, "calc", 8, "", "", 0, 0),
                "v2 commit sent");
    TEST_ASSERT(pump_until(c, [&] { return rollouts.find(402, r); }, 5000),
                "v2 commit reply arrived");
    TEST_ASSERT(r.ok, "v2 commit ok");
    TEST_ASSERT(r.version == 8, "v2 active after commit");

    // Rollback self-drives → kRolledBack; active version returns to v1 (7); fault ledger > 0
    TEST_ASSERT(rollout_status_until(c, rollouts, "calc", 8, 7, st, 10000),
                "faulted rollout rolls back");
    TEST_ASSERT(st.faults > 0, "window faults counted");
    RolloutReply after;
    const std::uint64_t probe = g_rollout_status_id++;
    TEST_ASSERT(send_module_rollout(c, probe, 4, "calc", 8, "", "", 0, 0),
                "post status sent");
    TEST_ASSERT(pump_until(c, [&] { return rollouts.find(probe, after); }, 5000),
                "post status reply arrived");
    TEST_ASSERT(after.version == 7, "rolled back to v1 baseline");

    // Host still serving (rollback does not interrupt: later evals reply normally)
    EvalLog evals;
    g_evals = &evals;
    TEST_ASSERT(send_debug_eval(c, 555, 0, "1+1"), "liveness eval sent");
    EvalReply ev;
    TEST_ASSERT(pump_until(c, [&] { return evals.find(555, ev); }, 5000),
                "liveness eval reply arrived");
    TEST_ASSERT(ev.ok && ev.result == "2", "host still serving after rollback");

    s.stop();
    c.manager.reset();
    g_rollouts = nullptr;
    g_evals = nullptr;
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Abort semantics (the stop-the-canary cleanup surface of P4): op3 at kCanaryPending discards the
// staging round and resets (the active module table is untouched); after reset, status shows the
// empty idle surface and commit is explicitly rejected; the next prepare starts from scratch (no
// half-open state is left to block the rollout).
bool test_module_rollout_abort_idle() {
    std::cout << "Running: test_module_rollout_abort_idle..." << std::endl;
    RolloutLog rollouts;
    g_rollouts = &rollouts;
    ServerEnd s;
    TEST_ASSERT(s.start(10), "server started");
    ClientEnd c;
    TEST_ASSERT(c.start(s.server->m1Link().listenPort()), "client dialed");
    TEST_ASSERT(pump_until(c, [&] {
                    return c.cell_link()->state() == link::LinkState::kUp;
                }, 5000), "link up");

    // Abort after prepare (canary not committed)
    TEST_ASSERT(send_module_rollout(c, 601, 1, "echo", 3, "", kModuleGood, 5, 0),
                "prepare sent");
    RolloutReply r;
    TEST_ASSERT(pump_until(c, [&] { return rollouts.find(601, r); }, 5000),
                "prepare reply arrived");
    TEST_ASSERT(r.ok && r.state == 2, "prepared to kCanaryPending");

    TEST_ASSERT(send_module_rollout(c, 602, 3, "echo", 3, "", "", 0, 0),
                "abort sent");
    TEST_ASSERT(pump_until(c, [&] { return rollouts.find(602, r); }, 5000),
                "abort reply arrived");
    TEST_ASSERT(r.ok, "abort accepted");
    TEST_ASSERT(r.state == 0, "aborted to idle");
    TEST_ASSERT(r.version == 0, "nothing activated by the aborted round");

    // After reset, status = empty surface; commit = explicit rejection (not silent)
    TEST_ASSERT(send_module_rollout(c, 603, 4, "echo", 3, "", "", 0, 0),
                "idle status sent");
    TEST_ASSERT(pump_until(c, [&] { return rollouts.find(603, r); }, 5000),
                "idle status reply arrived");
    TEST_ASSERT(r.ok && r.state == 0, "idle status ok");

    TEST_ASSERT(send_module_rollout(c, 604, 2, "echo", 3, "", "", 0, 0),
                "orphan commit sent");
    TEST_ASSERT(pump_until(c, [&] { return rollouts.find(604, r); }, 5000),
                "orphan commit reply arrived");
    TEST_ASSERT(!r.ok, "orphan commit rejected");
    TEST_ASSERT(r.detail.find("no rollout") != std::string::npos,
                "orphan commit names the missing rollout");

    // Orchestrator cleanup tail catching up to an already-reset world: abort is an idempotent no-op
    // (must not reject, must not create objects)
    TEST_ASSERT(send_module_rollout(c, 605, 3, "echo", 3, "", "", 0, 0),
                "idle abort sent");
    TEST_ASSERT(pump_until(c, [&] { return rollouts.find(605, r); }, 5000),
                "idle abort reply arrived");
    TEST_ASSERT(r.ok && r.state == 0, "abort is idempotent when idle");

    // Next round starts from scratch: prepare → commit → observation window → kPromoted
    TEST_ASSERT(send_module_rollout(c, 606, 1, "echo", 4, "", kModuleGood, 5, 0),
                "re-prepare sent");
    TEST_ASSERT(pump_until(c, [&] { return rollouts.find(606, r); }, 5000),
                "re-prepare reply arrived");
    TEST_ASSERT(r.ok && r.state == 2, "re-prepared after abort");
    TEST_ASSERT(send_module_rollout(c, 607, 2, "echo", 4, "", "", 0, 0),
                "re-commit sent");
    TEST_ASSERT(pump_until(c, [&] { return rollouts.find(607, r); }, 5000),
                "re-commit reply arrived");
    TEST_ASSERT(r.ok && r.state == 3, "re-committed to kObserving");

    RolloutReply st;
    TEST_ASSERT(rollout_status_until(c, rollouts, "echo", 4, 6, st, 10000),
                "re-rollout promotes");
    TEST_ASSERT(st.version == 4, "re-rolled version active");
    TEST_ASSERT(st.faults == 0, "re-rollout window zero faults");

    s.stop();
    c.manager.reset();
    g_rollouts = nullptr;
    std::cout << "  PASSED" << std::endl;
    return true;
}

#endif // !_WIN32

} // namespace

int main() {
    int failed = 0;
    if (!test_factory_smoke()) ++failed;
#if !defined(_WIN32)
    if (!test_intent_family_deferred_ack()) ++failed;
    if (!test_malformed_intent_rejected()) ++failed;
    if (!test_bare_intent_family_retired()) ++failed;
    if (!test_forbidden_and_unknown_ids_silent()) ++failed;
    if (!test_queue_full_backpressure_ack()) ++failed;
    if (!test_wrapped_envelope_intent()) ++failed;
    if (!test_wrapped_non_intent_inner_rejected()) ++failed;
    if (!test_debug_eval_roundtrip()) ++failed;
    if (!test_debug_eval_reject_face()) ++failed;
    if (!test_debug_eval_failure_surface()) ++failed;
    if (!test_intent_no_simulation_hosted_ack()) ++failed;
    if (!test_cell_reply_account_cleanup()) ++failed;
    if (!test_module_rollout_happy_path()) ++failed;
    if (!test_module_rollout_fault_rollback()) ++failed;
    if (!test_module_rollout_abort_idle()) ++failed;
#endif
    if (failed == 0) {
        std::cout << "ALL CELL M1 LINK TESTS PASSED" << std::endl;
        return 0;
    }
    std::cerr << failed << " cell m1 test(s) failed" << std::endl;
    return 1;
}
