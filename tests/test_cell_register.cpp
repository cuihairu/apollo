// End-to-end cell executor process registration (L101 first registration slice; contracts 960/961):
//   lifecycle: first registration admitted (reply echoes the management epoch + confirms cell_id, self-reported face enters the table) ->
//   same-ID same-epoch re-registration is an idempotent refresh (self-report updated, registration count unchanged) -> new epoch replaces
//   (restart generation change) -> stale epoch rejected (stale cannot overwrite, registration keeps the new epoch) -> a second
//   cell coexists;
//   invalid: cell_id=0 / start_epoch=0 explicitly rejected (code 4, not entered into the table),
//   request_id=0 reserved (no receipt, no registration);
//   malformed: truncated frames rejected and counted (registry untouched, rejection does not stall the link).
// Source of truth for assertions: 961 receipt contents + the WorldApp registry observation face (logs do not count).
// The server gameLoop pumps itself; this thread pumps the client (same convention as test_world_drain).
// No GTest: plain asserts with a main() rollup.
#include "world_app/world_app.hpp"
#include "world_app/cell_register_client.hpp"
#include "world_app/m1_link_server.hpp"
#include "apollo/protocol/messages.hpp"
#include "apollo/protocol/codec.hpp"
#include "cell_host.hpp"  // cell_test::CellHost (D24 timeline example: real executor assembly)
#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/linktrace/envelope.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"

#include <chrono>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
namespace link = apollo::net::link;
namespace wire = apollo::net::wire;
namespace trace = apollo::net::trace;
namespace protocol = apollo::protocol;  // D24 timeline example: intent frame construction (same convention as test_cell_app)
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
constexpr std::uint16_t kRegisterRequestId = id_of(MsgId::cell_register_request);
constexpr std::uint16_t kRegisterReplyId = id_of(MsgId::cell_register_reply);
constexpr std::uint16_t kSpaceAssignId = id_of(MsgId::cell_space_assign);
constexpr std::uint16_t kRetireRequestId = id_of(MsgId::cell_retire_request);
constexpr std::uint16_t kRetireReplyId = id_of(MsgId::cell_retire_reply);
constexpr std::uint16_t kSpaceCreateRequestId = id_of(MsgId::space_create_request);
constexpr std::uint16_t kSpaceCreateReplyId = id_of(MsgId::space_create_reply);
constexpr std::uint16_t kSpaceReportId = id_of(MsgId::cell_space_report);
constexpr std::uint16_t kIntentEnvelopeId = id_of(MsgId::internal_envelope);
const char* kRouteJson = APOLLO_TEST_ROUTE_JSON;

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// 961 receipt ledger (written by the cell dispatcher; read by register_roundtrip; tests are serial, injected by pointer).
struct RegisterReply {
    bool accepted = false;
    std::int32_t code = 0;
    std::uint64_t management_epoch = 0;
    std::uint64_t assigned_cell_id = 0;
    std::string detail;
};

std::mutex g_replies_mutex;
std::map<std::uint64_t, RegisterReply>* g_replies = nullptr;

// 962 assignment ledger (same convention as above: dispatcher writes / asserts read; pointer injection + serial).
struct SpaceAssignFrame {
    std::uint64_t version = 0;
    std::uint64_t management_epoch = 0;
    std::uint64_t assigned_cell_id = 0;
    bool ready = false;
};
std::mutex g_assigns_mutex;
std::map<std::uint64_t, SpaceAssignFrame>* g_assigns = nullptr;  // space_id → frame

// 966 retire receipt ledger (same convention as above: dispatcher writes / asserts read; pointer injection + serial).
struct RetireReply {
    bool accepted = false;
    std::int32_t code = 0;
    std::uint64_t cell_id = 0;
    std::uint64_t management_epoch = 0;
    std::string detail;
};
std::mutex g_retire_replies_mutex;
std::map<std::uint64_t, RetireReply>* g_retire_replies = nullptr;

// 971 dynamic-create assignment receipt ledger (same convention as above: dispatcher writes / asserts read; pointer injection + serial).
struct SpaceCreateReply {
    std::uint64_t space_id = 0;
    std::uint64_t cell_id = 0;
    std::int32_t code = -1;
};
std::mutex g_space_create_replies_mutex;
std::map<std::uint64_t, SpaceCreateReply>* g_space_create_replies = nullptr;

// Cell-side projection: the cell->World M1 control admission face (raw 960 uplink, 961 booked by request_id
// there). peer self-name = link name (the server replies over the link by name and records it in the registry).
struct CellEnd {
    std::unique_ptr<link::RouteTable> table;
    std::unique_ptr<link::LinkManager> manager;

    bool start(std::uint16_t port, const char* self_name = "cell-x") {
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
        mc.self_name = self_name;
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
        dispatcher.set_handler(kRegisterReplyId,
                               [](std::uint16_t, const std::uint8_t* data,
                                  std::size_t size) {
                                   std::vector<wire::FieldValue> fields;
                                   if (!wire::decode_payload(kRegisterReplyId, data, size,
                                                             fields)
                                       || fields.size() != 6) {
                                       return;
                                   }
                                   RegisterReply r;
                                   r.accepted = fields[1].integer != 0;
                                   r.code = static_cast<std::int32_t>(fields[2].integer);
                                   r.management_epoch =
                                       static_cast<std::uint64_t>(fields[3].integer);
                                   r.assigned_cell_id =
                                       static_cast<std::uint64_t>(fields[4].integer);
                                   r.detail = fields[5].text;
                                   const auto request_id =
                                       static_cast<std::uint64_t>(fields[0].integer);
                                   std::lock_guard<std::mutex> lock(g_replies_mutex);
                                   if (g_replies != nullptr) {
                                       (*g_replies)[request_id] = std::move(r);
                                   }
                               });
        // 962 assignment (World pushes; assertion face of test_cell_space_assignment)
        dispatcher.set_handler(kSpaceAssignId,
                               [](std::uint16_t, const std::uint8_t* data,
                                  std::size_t size) {
                                   std::vector<wire::FieldValue> fields;
                                   if (!wire::decode_payload(kSpaceAssignId, data, size,
                                                             fields)
                                       || fields.size() != 5) {
                                       return;
                                   }
                                   SpaceAssignFrame f;
                                   f.version = static_cast<std::uint64_t>(fields[0].integer);
                                   f.management_epoch =
                                       static_cast<std::uint64_t>(fields[1].integer);
                                   f.assigned_cell_id =
                                       static_cast<std::uint64_t>(fields[3].integer);
                                   f.ready = fields[4].integer != 0;
                                   const auto space_id =
                                       static_cast<std::uint64_t>(fields[2].integer);
                                   std::lock_guard<std::mutex> lock(g_assigns_mutex);
                                   if (g_assigns != nullptr) {
                                       (*g_assigns)[space_id] = f;
                                   }
                               });
        // 966 retire receipt (World replies; assertion face of test_cell_retire_management_command)
        dispatcher.set_handler(kRetireReplyId,
                               [](std::uint16_t, const std::uint8_t* data,
                                  std::size_t size) {
                                   std::vector<wire::FieldValue> fields;
                                   if (!wire::decode_payload(kRetireReplyId, data, size,
                                                             fields)
                                       || fields.size() != 6) {
                                       return;
                                   }
                                   RetireReply r;
                                   r.accepted = fields[1].integer != 0;
                                   r.code = static_cast<std::int32_t>(fields[2].integer);
                                   r.management_epoch =
                                       static_cast<std::uint64_t>(fields[3].integer);
                                   r.cell_id =
                                       static_cast<std::uint64_t>(fields[4].integer);
                                   r.detail = fields[5].text;
                                   const auto request_id =
                                       static_cast<std::uint64_t>(fields[0].integer);
                                   std::lock_guard<std::mutex> lock(
                                       g_retire_replies_mutex);
                                   if (g_retire_replies != nullptr) {
                                       (*g_retire_replies)[request_id] = std::move(r);
                                   }
                               });
        // 971 dynamic-create assignment receipt (World replies; assertion face of test_cell_space_create_dynamic)
        dispatcher.set_handler(kSpaceCreateReplyId,
                               [](std::uint16_t, const std::uint8_t* data,
                                  std::size_t size) {
                                   std::vector<wire::FieldValue> fields;
                                   if (!wire::decode_payload(kSpaceCreateReplyId, data,
                                                             size, fields)
                                       || fields.size() != 4) {
                                       return;
                                   }
                                   SpaceCreateReply r;
                                   r.space_id =
                                       static_cast<std::uint64_t>(fields[1].integer);
                                   r.cell_id =
                                       static_cast<std::uint64_t>(fields[2].integer);
                                   r.code = static_cast<std::int32_t>(fields[3].integer);
                                   const auto request_id =
                                       static_cast<std::uint64_t>(fields[0].integer);
                                   std::lock_guard<std::mutex> lock(
                                       g_space_create_replies_mutex);
                                   if (g_space_create_replies != nullptr) {
                                       (*g_space_create_replies)[request_id] = r;
                                   }
                               });
        // 932 intent-forwarding reception (multi-cell routing test; World forwards to the cell verbatim) --
        // records the raw packed payload; the test side unpacks it and asserts the routing target.
        dispatcher.set_handler(kIntentEnvelopeId,
                               [this](std::uint16_t, const std::uint8_t* data,
                                      std::size_t size) {
                                   std::lock_guard<std::mutex> lock(envelope_mutex_);
                                   received_envelopes_.emplace_back(data, data + size);
                               });
        return true;
    }

    void pump() { manager->pump(now_ms()); }

    bool up() { return manager->link("world")->state() == link::LinkState::kUp; }

    bool send_register(std::uint64_t request_id, std::uint64_t cell_id,
                       std::uint64_t start_epoch, const std::string& host,
                       std::int32_t port, std::int32_t capabilities,
                       std::int64_t compat, std::int32_t load,
                       std::int32_t drain_state, bool ready,
                       const std::string& credential = "") {
        std::vector<wire::FieldValue> f(11);
        f[0].integer = static_cast<std::int64_t>(request_id);
        f[1].integer = static_cast<std::int64_t>(cell_id);
        f[2].integer = static_cast<std::int64_t>(start_epoch);
        f[3].text = host;
        f[4].integer = port;
        f[5].integer = capabilities;
        f[6].integer = compat;
        f[7].integer = load;
        f[8].integer = drain_state;
        f[9].integer = ready ? 1 : 0;
        f[10].text = credential;
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kRegisterRequestId, f, payload)) {
            return false;
        }
        return manager->link("world")
                   ->send(kRegisterRequestId, payload.data(), payload.size(),
                          link::SendClass::kReliable)
               == link::SendCode::kAccepted;
    }

    // Truncated frame: a valid 960 payload cut short (decode must fail -> server rejection counter).
    bool send_truncated_register(std::uint64_t request_id) {
        std::vector<wire::FieldValue> f(11);
        f[0].integer = static_cast<std::int64_t>(request_id);
        f[1].integer = 5;
        f[2].integer = 1;
        f[3].text = "127.0.0.1";
        f[4].integer = 9201;
        f[5].integer = 1;
        f[6].integer = world_app::contract_compat_projection();
        f[7].integer = 10;
        f[8].integer = 0;
        f[9].integer = 1;
        f[10].text = "";
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kRegisterRequestId, f, payload)) {
            return false;
        }
        payload.resize(payload.size() / 2);  // truncated -> decode fails
        return manager->link("world")
                   ->send(kRegisterRequestId, payload.data(), payload.size(),
                          link::SendClass::kReliable)
               == link::SendCode::kAccepted;
    }

    // Legacy 960 frame (10 fields, no 11th credential field): backward-compatible wire format.
    bool send_register_legacy_10(std::uint64_t request_id, std::uint64_t cell_id,
                                 std::uint64_t start_epoch, const std::string& host,
                                 std::int32_t port, std::int32_t capabilities,
                                 std::int64_t compat, std::int32_t load,
                                 std::int32_t drain_state, bool ready) {
        std::vector<wire::FieldValue> f(10);
        f[0].integer = static_cast<std::int64_t>(request_id);
        f[1].integer = static_cast<std::int64_t>(cell_id);
        f[2].integer = static_cast<std::int64_t>(start_epoch);
        f[3].text = host;
        f[4].integer = port;
        f[5].integer = capabilities;
        f[6].integer = compat;
        f[7].integer = load;
        f[8].integer = drain_state;
        f[9].integer = ready ? 1 : 0;
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload_fields(kRegisterRequestId, f, payload, 10)) {
            return false;
        }
        return manager->link("world")
                   ->send(kRegisterRequestId, payload.data(), payload.size(),
                          link::SendClass::kReliable)
               == link::SendCode::kAccepted;
    }

    // 963 retire command (same entry point as fleetctl; op literals = 963 contract vocabulary 1=begin 2=cancel).
    bool send_retire(std::uint64_t request_id, std::int32_t op,
                     std::uint64_t cell_id) {
        std::vector<wire::FieldValue> f(3);
        f[0].integer = static_cast<std::int64_t>(request_id);
        f[1].integer = op;
        f[2].integer = static_cast<std::int64_t>(cell_id);
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kRetireRequestId, f, payload)) {
            return false;
        }
        return manager->link("world")
                   ->send(kRetireRequestId, payload.data(), payload.size(),
                          link::SendClass::kReliable)
               == link::SendCode::kAccepted;
    }

    // Truncated frame: a valid 963 payload cut short (decode must fail -> server rejection counter).
    bool send_truncated_retire(std::uint64_t request_id) {
        std::vector<wire::FieldValue> f(3);
        f[0].integer = static_cast<std::int64_t>(request_id);
        f[1].integer = 1;
        f[2].integer = 51;
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kRetireRequestId, f, payload)) {
            return false;
        }
        payload.resize(payload.size() / 2);  // truncated -> decode fails
        return manager->link("world")
                   ->send(kRetireRequestId, payload.data(), payload.size(),
                          link::SendClass::kReliable)
               == link::SendCode::kAccepted;
    }

    // 970 dynamic-create command (same entry point as fleetctl; L134 dynamic-create assignment path batch).
    bool send_space_create(std::uint64_t request_id, std::uint64_t cell_id) {
        std::vector<wire::FieldValue> f(2);
        f[0].integer = static_cast<std::int64_t>(request_id);
        f[1].integer = static_cast<std::int64_t>(cell_id);
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kSpaceCreateRequestId, f, payload)) {
            return false;
        }
        return manager->link("world")
                   ->send(kSpaceCreateRequestId, payload.data(), payload.size(),
                          link::SendClass::kReliable)
               == link::SendCode::kAccepted;
    }

    // 967 self-report (reconciliation batch B): one frame per Space for the applied ownership view.
    bool send_space_report(std::uint64_t request_id, std::uint64_t cell_id,
                           std::uint64_t start_epoch, std::uint64_t space_id,
                           std::uint64_t applied_version,
                           std::uint64_t applied_mgmt_epoch) {
        std::vector<wire::FieldValue> f(6);
        f[0].integer = static_cast<std::int64_t>(request_id);
        f[1].integer = static_cast<std::int64_t>(cell_id);
        f[2].integer = static_cast<std::int64_t>(start_epoch);
        f[3].integer = static_cast<std::int64_t>(space_id);
        f[4].integer = static_cast<std::int64_t>(applied_version);
        f[5].integer = static_cast<std::int64_t>(applied_mgmt_epoch);
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kSpaceReportId, f, payload)) {
            return false;
        }
        return manager->link("world")
                   ->send(kSpaceReportId, payload.data(), payload.size(),
                          link::SendClass::kReliable)
               == link::SendCode::kAccepted;
    }

    // 932 internal_envelope uplink (multi-cell routing test): the pack output is sent directly to World
    // (send wraps it in a u16 envelope itself).
    bool send_envelope(const std::vector<std::uint8_t>& packed) {
        auto* link = manager->link("world");
        if (link == nullptr) {
            return false;
        }
        return link->send(kIntentEnvelopeId, packed.data(), packed.size(),
                          link::SendClass::kReliable) == link::SendCode::kAccepted;
    }

    // Received 932 forwarding count (assertion face of the World->cell routing test; read under serial pumping).
    std::size_t envelope_count() const {
        std::lock_guard<std::mutex> lock(envelope_mutex_);
        return received_envelopes_.size();
    }
    std::size_t envelope_count_clear() {
        std::lock_guard<std::mutex> lock(envelope_mutex_);
        const auto n = received_envelopes_.size();
        received_envelopes_.clear();
        return n;
    }
    // Unpacked routing hints (most recent forward; cell executor semantics = unpack_envelope verbatim).
    bool last_envelope_hints(std::uint64_t& space_id, std::uint64_t& cell_id) const {
        std::lock_guard<std::mutex> lock(envelope_mutex_);
        if (received_envelopes_.empty()) {
            return false;
        }
        trace::EnvelopeFields env;
        const auto& raw = received_envelopes_.back();
        if (!trace::unpack_envelope(raw.data(), raw.size(), env)) {
            return false;
        }
        space_id = env.space_id;
        cell_id = env.cell_id;
        return true;
    }

    mutable std::mutex envelope_mutex_;
    std::vector<std::vector<std::uint8_t>> received_envelopes_;
};

// One 960 shot + wait for 961 (correlated by request_id; the server gameLoop pumps itself, this thread pumps the client).
// Cases expecting no receipt (reserved request_id=0) are judged failed by timeout.
bool register_roundtrip(CellEnd& cell, std::uint64_t request_id, std::uint64_t cell_id,
                        std::uint64_t start_epoch, const std::string& host,
                        std::int32_t port, std::int32_t capabilities, std::int32_t load,
                        std::int32_t drain_state, bool ready, RegisterReply& out,
                        std::int64_t compat = world_app::contract_compat_projection(),
                        const std::string& credential = "",
                        int timeout_ms = 5000) {
    if (!cell.send_register(request_id, cell_id, start_epoch, host, port, capabilities,
                            compat, load, drain_state, ready, credential)) {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        cell.pump();
        {
            std::lock_guard<std::mutex> lock(g_replies_mutex);
            const auto it = g_replies->find(request_id);
            if (it != g_replies->end()) {
                out = it->second;
                return true;
            }
        }
        std::this_thread::sleep_for(10ms);
    }
    return false;
}

// One 963 shot + wait for 966 (correlated by request_id; the server gameLoop pumps itself, this thread pumps the client).
// Cases expecting no receipt (reserved request_id=0) are judged failed by timeout.
bool retire_roundtrip(CellEnd& cell, std::uint64_t request_id, std::int32_t op,
                      std::uint64_t cell_id, RetireReply& out, int timeout_ms = 5000) {
    if (!cell.send_retire(request_id, op, cell_id)) {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        cell.pump();
        {
            std::lock_guard<std::mutex> lock(g_retire_replies_mutex);
            const auto it = g_retire_replies->find(request_id);
            if (it != g_retire_replies->end()) {
                out = it->second;
                return true;
            }
        }
        std::this_thread::sleep_for(10ms);
    }
    return false;
}

// One 970 shot + wait for 971 (correlated by request_id; the server gameLoop pumps itself, this thread pumps the client).
bool space_create_roundtrip(CellEnd& cell, std::uint64_t request_id,
                            std::uint64_t cell_id, SpaceCreateReply& out,
                            int timeout_ms = 5000) {
    if (!cell.send_space_create(request_id, cell_id)) {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        cell.pump();
        {
            std::lock_guard<std::mutex> lock(g_space_create_replies_mutex);
            const auto it = g_space_create_replies->find(request_id);
            if (it != g_space_create_replies->end()) {
                out = it->second;
                return true;
            }
        }
        std::this_thread::sleep_for(10ms);
    }
    return false;
}

// Server shell: WorldApp (m1Port 0 = kernel-assigned; the journal host has moved to base).
// m1AuthorityEpoch = management epoch injection (§5.7 pass-through; echoed in 961, assertion face).
// fixed_m1_port non-zero = bind that port (restart at the same address -- used by the link-loss freeze / redial examples; 0 = kernel-assigned).
struct WorldEnd {
    WorldAppConfig config;
    std::unique_ptr<WorldApp> world;
    std::uint16_t fixed_m1_port = 0;

    bool start(std::uint32_t world_id) {
        config.worldId = world_id;
        config.host = "127.0.0.1";
        config.m1Port = fixed_m1_port;
        config.m1RouteJson = kRouteJson;
        if (config.m1AuthorityEpoch == 0) {
            config.m1AuthorityEpoch = 77;
        }
        std::cout << "  shell boot epoch=" << config.m1AuthorityEpoch
                  << " journal=" << config.worldJournalPath << std::endl;
        config.tickRateMs = 20;
        try {
            world = std::make_unique<WorldApp>(config);
            world->start();
        } catch (const std::exception& e) {
            std::cout << "  world start failed: " << e.what() << std::endl;
            return false;
        }
        return world->m1Link().listenPort() != 0;
    }

    void stop() {
        if (world) {
            world->stop();
            world.reset();
        }
    }
};

// Dial-and-wire: the cell (960 control plane) dials the WorldApp M1 endpoint and waits for the link to come up. The self name is configurable
// (multi-cell coexistence cases must use distinct names -- the duplicate-name dual-active race belongs to the L101 stale-executor isolation batch).
bool dial_cell(WorldEnd& server, CellEnd& cell, const char* self_name = "cell-x") {
    if (!cell.start(server.world->m1Link().listenPort(), self_name)) {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!cell.up()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        cell.pump();
        std::this_thread::sleep_for(10ms);
    }
    return true;
}

// ---------- lifecycle: epoch rules (same-epoch idempotent / new-epoch replace / stale-epoch reject) ----------

bool test_cell_register_lifecycle() {
    std::cout << "Running: test_cell_register_lifecycle..." << std::endl;
    WorldEnd server;
    TEST_ASSERT(server.start(111), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    CellEnd cell;
    TEST_ASSERT(dial_cell(server, cell), "cell dialed");

    // First registration: admitted + management epoch echoed back + cell_id confirmed
    RegisterReply r;
    TEST_ASSERT(register_roundtrip(cell, 9001, 7, 1, "127.0.0.1", 9201, 1, 30, 0, true,
                                   r),
                "first register reply arrived");
    TEST_ASSERT(r.accepted, "first accepted");
    TEST_ASSERT(r.code == world_app::kCellRegisterAccepted, "first code accepted");
    TEST_ASSERT(r.management_epoch == 77, "management epoch echoed");
    TEST_ASSERT(r.assigned_cell_id == 7, "cell id confirmed");
    TEST_ASSERT(server.world->registered_cell_count() == 1, "one registration");
    const auto* reg = server.world->find_cell_registration(7);
    TEST_ASSERT(reg != nullptr, "registration recorded");
    TEST_ASSERT(reg->start_epoch == 1, "epoch recorded");
    TEST_ASSERT(reg->host == "127.0.0.1", "host recorded");
    TEST_ASSERT(reg->port == 9201, "port recorded");
    TEST_ASSERT(reg->capabilities == 1, "capabilities recorded");
    TEST_ASSERT(reg->load == 30, "load recorded");
    TEST_ASSERT(reg->drain_state == 0, "drain state recorded");
    TEST_ASSERT(reg->ready, "ready recorded");
    TEST_ASSERT(reg->registered_at_ms != 0, "registered_at recorded");
    TEST_ASSERT(reg->peer == "cell-x", "peer recorded");

    // Same-epoch re-registration: idempotent refresh (self-report updated, registration count unchanged, epoch unchanged)
    TEST_ASSERT(register_roundtrip(cell, 9002, 7, 1, "127.0.0.1", 9201, 1, 55, 1, false,
                                   r),
                "same-epoch reply arrived");
    TEST_ASSERT(r.accepted, "same-epoch accepted");
    TEST_ASSERT(r.code == world_app::kCellRegisterAcceptedIdempotent,
                "same-epoch code idempotent");
    TEST_ASSERT(server.world->registered_cell_count() == 1, "count unchanged");
    reg = server.world->find_cell_registration(7);
    TEST_ASSERT(reg != nullptr, "registration still present");
    TEST_ASSERT(reg->start_epoch == 1, "epoch unchanged");
    TEST_ASSERT(reg->load == 55, "load refreshed");
    TEST_ASSERT(reg->drain_state == 1, "drain refreshed");
    TEST_ASSERT(!reg->ready, "ready refreshed");

    // New epoch replaces (restart generation change)
    TEST_ASSERT(register_roundtrip(cell, 9003, 7, 3, "127.0.0.1", 9201, 1, 10, 0, true,
                                   r),
                "new-epoch reply arrived");
    TEST_ASSERT(r.accepted && r.code == world_app::kCellRegisterAccepted,
                "new epoch accepted");
    reg = server.world->find_cell_registration(7);
    TEST_ASSERT(reg != nullptr && reg->start_epoch == 3, "epoch replaced");

    // Stale epoch rejected: cannot overwrite the new registration (epoch and self-report both preserved)
    TEST_ASSERT(register_roundtrip(cell, 9004, 7, 2, "10.0.0.9", 9999, 9, 99, 2, false,
                                   r),
                "stale reply arrived");
    TEST_ASSERT(!r.accepted, "stale rejected");
    TEST_ASSERT(r.code == world_app::kCellRegisterRejectedStaleEpoch, "stale code");
    TEST_ASSERT(r.detail.find("stale") != std::string::npos, "stale detail");
    reg = server.world->find_cell_registration(7);
    TEST_ASSERT(reg != nullptr && reg->start_epoch == 3, "epoch not downgraded");
    TEST_ASSERT(reg != nullptr && reg->load == 10, "load not overwritten");
    TEST_ASSERT(reg != nullptr && reg->host == "127.0.0.1", "host not overwritten");

    // Second cell coexists
    TEST_ASSERT(register_roundtrip(cell, 9005, 8, 1, "127.0.0.1", 9202, 2, 0, 0, false,
                                   r),
                "second cell reply arrived");
    TEST_ASSERT(r.accepted && r.code == world_app::kCellRegisterAccepted,
                "second accepted");
    TEST_ASSERT(server.world->registered_cell_count() == 2, "two registrations");
    TEST_ASSERT(server.world->find_cell_registration(8) != nullptr, "second recorded");

    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- invalid: illegal identity/epoch explicitly rejected; request_id=0 reserved ----------

bool test_cell_register_invalid_and_reserved() {
    std::cout << "Running: test_cell_register_invalid_and_reserved..." << std::endl;
    WorldEnd server;
    TEST_ASSERT(server.start(112), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    CellEnd cell;
    TEST_ASSERT(dial_cell(server, cell), "cell dialed");

    // request_id = 0 reserved: no receipt, no registration (500ms window judges failure)
    RegisterReply r;
    TEST_ASSERT(!register_roundtrip(cell, 0, 9, 1, "127.0.0.1", 9201, 1, 10, 0, true, r,
                                    world_app::contract_compat_projection(), "", 500),
                "request_id 0 silent");
    TEST_ASSERT(server.world->registered_cell_count() == 0, "no registration");

    // cell_id = 0: explicitly rejected (logical ID missing -- PID/IP are not an identity)
    TEST_ASSERT(register_roundtrip(cell, 9006, 0, 1, "127.0.0.1", 9201, 1, 10, 0, true,
                                   r),
                "invalid cell_id reply arrived");
    TEST_ASSERT(!r.accepted, "invalid rejected");
    TEST_ASSERT(r.code == world_app::kCellRegisterRejectedInvalid, "invalid code");
    TEST_ASSERT(r.detail.find("invalid") != std::string::npos, "invalid detail");

    // start_epoch = 0: explicitly rejected (epoch missing)
    TEST_ASSERT(register_roundtrip(cell, 9007, 9, 0, "127.0.0.1", 9201, 1, 10, 0, true,
                                   r),
                "invalid epoch reply arrived");
    TEST_ASSERT(!r.accepted, "invalid epoch rejected");
    TEST_ASSERT(r.code == world_app::kCellRegisterRejectedInvalid, "invalid epoch code");

    TEST_ASSERT(server.world->registered_cell_count() == 0, "registry untouched");
    TEST_ASSERT(server.world->find_cell_registration(9) == nullptr, "no cell 9");

    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- malformed: truncated frames rejected and counted (registry untouched, rejection does not stall the link) ----------

bool test_cell_register_malformed_rejected() {
    std::cout << "Running: test_cell_register_malformed_rejected..." << std::endl;
    WorldEnd server;
    TEST_ASSERT(server.start(113), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    CellEnd cell;
    TEST_ASSERT(dial_cell(server, cell), "cell dialed");

    const auto baseline = server.world->m1Link().rejectedFrames();
    TEST_ASSERT(cell.send_truncated_register(9500), "truncated frame sent");
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (server.world->m1Link().rejectedFrames() == baseline) {
        cell.pump();
        if (std::chrono::steady_clock::now() > deadline) {
            break;
        }
        std::this_thread::sleep_for(10ms);
    }
    TEST_ASSERT(server.world->m1Link().rejectedFrames() == baseline + 1,
                "malformed counted once");
    TEST_ASSERT(server.world->registered_cell_count() == 0, "registry untouched");
    TEST_ASSERT(server.world->find_cell_registration(5) == nullptr, "no ghost cell");

    // Admissions continue normally after a rejection (rejection does not stall the link)
    RegisterReply r;
    TEST_ASSERT(register_roundtrip(cell, 9501, 6, 1, "127.0.0.1", 9201, 1, 5, 0, true,
                                   r),
                "register still works after reject");
    TEST_ASSERT(r.accepted, "accepted after reject");

    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- production client: real CellRegisterClient dial-and-wire registration + idempotent redial ----------

template <typename Pred>
bool wait_until(Pred&& done, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (done()) return true;
        std::this_thread::sleep_for(10ms);
    }
    return done();
}

bool test_production_client_registers_and_redials() {
    std::cout << "Running: test_production_client_registers_and_redials..." << std::endl;
    WorldEnd server;
    TEST_ASSERT(server.start(114), "world started with M1 port");

    world_app::CellRegisterConfig cfg;
    cfg.world_host = "127.0.0.1";
    cfg.world_port = server.world->m1Link().listenPort();
    cfg.cell_id = 42;
    cfg.advertise_host = "127.0.0.1";
    cfg.advertise_port = 8801;
    cfg.start_epoch = 5;
    cfg.route_json = kRouteJson;
    cfg.heartbeat_ms = 0;  // 0 = off (this example pins only the kUp-transition single-shot form; heartbeats belong to the next one)
    auto client = world_app::makeCellRegisterClient(cfg);
    TEST_ASSERT(client->start(), "client started");
    // The server gameLoop pumps admissions itself; this thread pumps the client (same convention as test_world_drain).
    TEST_ASSERT(wait_until([&] {
                    client->pump(now_ms());
                    return server.world->find_cell_registration(42) != nullptr
                           && client->state().replies >= 1;
                }, 5000),
                "first registration roundtrip");
    TEST_ASSERT(client->linkUp(), "client link up");

    // Receipt ledger: the admission verdict surfaces verbatim (code / management epoch / confirmed ID)
    const auto st = client->state();
    TEST_ASSERT(st.sent, "request sent");
    TEST_ASSERT(st.accepted, "accepted");
    TEST_ASSERT(st.code == world_app::kCellRegisterAccepted, "code accepted");
    TEST_ASSERT(st.management_epoch == 77, "management epoch echoed");
    TEST_ASSERT(st.assigned_cell_id == 42, "cell id confirmed");
    TEST_ASSERT(st.attempts == 1 && st.replies == 1, "attempt/reply counted once");

    // World-side registry: self-reported face + peer self name recorded in the table
    const auto* reg = server.world->find_cell_registration(42);
    TEST_ASSERT(reg != nullptr, "registry entry");
    TEST_ASSERT(reg->start_epoch == 5, "epoch recorded");
    TEST_ASSERT(reg->host == "127.0.0.1", "advertise host recorded");
    TEST_ASSERT(reg->port == 8801, "advertise port recorded");
    TEST_ASSERT(reg->drain_state == 0 && reg->ready, "serving and ready recorded");
    TEST_ASSERT(reg->peer == "cell-42", "peer self name recorded");
    TEST_ASSERT(server.world->registered_cell_count() == 1, "one registration");

    // Redial (reconnect after link loss, same epoch) -> idempotent refresh code 2; the self-reported drain state travels along and updates
    client->setReportedDrainState(1);
    client->stop();
    TEST_ASSERT(client->start(), "client re-dialed");
    TEST_ASSERT(wait_until([&] {
                    client->pump(now_ms());
                    return client->state().replies >= 2;
                }, 5000),
                "second registration roundtrip");
    const auto st2 = client->state();
    TEST_ASSERT(st2.code == world_app::kCellRegisterAcceptedIdempotent,
                "same epoch idempotent");
    TEST_ASSERT(st2.attempts == 2 && st2.replies == 2, "attempt/reply accumulated");
    reg = server.world->find_cell_registration(42);
    TEST_ASSERT(reg != nullptr && reg->drain_state == 1, "drain refreshed on redial");
    TEST_ASSERT(reg != nullptr && reg->start_epoch == 5, "epoch unchanged");
    TEST_ASSERT(server.world->registered_cell_count() == 1, "count unchanged");

    // New-epoch redial (restart generation semantics: the old process exits first, the new process registers with a new epoch) -> replace code 1.
    // The old client must stop first -- dual-active peers with the same name (two links for the same cell-42) are not this example's semantics;
    // the same-name link replacement race belongs to the L101 stale-executor isolation batch.
    client->stop();
    cfg.start_epoch = 6;
    auto client2 = world_app::makeCellRegisterClient(cfg);
    TEST_ASSERT(client2->start(), "second client started");
    TEST_ASSERT(wait_until([&] {
                    client2->pump(now_ms());
                    return client2->state().replies >= 1;
                }, 5000),
                "third registration roundtrip");
    TEST_ASSERT(client2->state().code == world_app::kCellRegisterAccepted,
                "new epoch replaced");
    reg = server.world->find_cell_registration(42);
    TEST_ASSERT(reg != nullptr && reg->start_epoch == 6, "epoch replaced in registry");
    TEST_ASSERT(server.world->registered_cell_count() == 1, "still one cell");

    client2->stop();
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_production_client_invalid_config() {
    std::cout << "Running: test_production_client_invalid_config..." << std::endl;
    // Missing cell_id = assembly rejection
    world_app::CellRegisterConfig bad;
    bad.world_host = "127.0.0.1";
    bad.world_port = 9;
    bad.cell_id = 0;
    bad.route_json = kRouteJson;
    auto client = world_app::makeCellRegisterClient(bad);
    TEST_ASSERT(!client->start(), "cell id 0 rejected");
    TEST_ASSERT(!client->linkUp(), "no link");
    const auto st = client->state();
    TEST_ASSERT(!st.sent && st.attempts == 0, "nothing sent");

    // Missing route table = assembly rejection
    world_app::CellRegisterConfig bad2 = bad;
    bad2.cell_id = 1;
    bad2.route_json.clear();
    auto client2 = world_app::makeCellRegisterClient(bad2);
    TEST_ASSERT(!client2->start(), "empty route json rejected");

    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- heartbeat + expiry: heartbeats keep alive / silence expires and removes / re-registration after expiry ----------
// World expiry window cellExpiryMs = the server unilaterally adjudicates registry liveness (last-heard = the registered_at_ms refreshed by every
// admission); a heartbeat = periodic 960 taking the idempotent-refresh path (doubling as the 961
// lost-receipt retry). Expiry = remove the whole entry; the epoch watermark (the highest epoch this process has ever admitted)
// is kept -- a stale-epoch resurrection is rejected code 3, a same-epoch resurrection is still admitted as first registration (isolation slice in
// test_stale_epoch_watermark_isolation); persistent tombstones follow the management journal batch.

bool test_cell_heartbeat_and_expiry() {
    std::cout << "Running: test_cell_heartbeat_and_expiry..." << std::endl;
    WorldEnd server;
    server.config.cellExpiryMs = 150;  // test window (production default 30000)
    TEST_ASSERT(server.start(115), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;

    // Phase 1: register via raw 960 then go silent -> whole entry removed within the expiry window
    CellEnd cell;
    TEST_ASSERT(dial_cell(server, cell), "cell dialed");
    RegisterReply r;
    TEST_ASSERT(register_roundtrip(cell, 9601, 7, 1, "127.0.0.1", 9201, 1, 10, 0, true, r),
                "register accepted");
    TEST_ASSERT(r.code == world_app::kCellRegisterAccepted, "code accepted");
    TEST_ASSERT(server.world->registered_cell_count() == 1, "one registration");
    // Silence (no more pumping, no more 960 sends), wait out the expiry window + a sweep tick (the server gameLoop pumps itself)
    TEST_ASSERT(wait_until([&] {
                    return server.world->find_cell_registration(7) == nullptr;
                }, 3000),
                "expired entry removed");
    TEST_ASSERT(server.world->registered_cell_count() == 0, "registry empty");

    // Same-epoch re-registration after expiry -> admitted as first registration (registration forgotten; same-epoch = the watermark does not block, see the isolation slice)
    TEST_ASSERT(register_roundtrip(cell, 9602, 7, 1, "127.0.0.1", 9201, 1, 10, 0, true, r),
                "re-register after expiry reply arrived");
    TEST_ASSERT(r.accepted && r.code == world_app::kCellRegisterAccepted,
                "re-register after expiry = fresh admission");
    TEST_ASSERT(server.world->registered_cell_count() == 1, "re-registered");

    // Phase 2: production client periodic heartbeats > expiry window keep it alive continuously
    world_app::CellRegisterConfig cfg;
    cfg.world_host = "127.0.0.1";
    cfg.world_port = server.world->m1Link().listenPort();
    cfg.cell_id = 42;
    cfg.advertise_host = "127.0.0.1";
    cfg.advertise_port = 8801;
    cfg.start_epoch = 5;
    cfg.route_json = kRouteJson;
    cfg.heartbeat_ms = 40;  // test window (production default 5000; 0 = off = transition single-shot form only)
    auto client = world_app::makeCellRegisterClient(cfg);
    TEST_ASSERT(client->start(), "heartbeat client started");
    TEST_ASSERT(wait_until([&] {
                    client->pump(now_ms());
                    return client->state().replies >= 1;
                }, 5000),
                "first heartbeat roundtrip");

    // Keep running > 3x the expiry window: heartbeats refresh last-heard -> the entry is not removed
    const auto keep_deadline = std::chrono::steady_clock::now() + 600ms;
    while (std::chrono::steady_clock::now() < keep_deadline) {
        client->pump(now_ms());
        std::this_thread::sleep_for(10ms);
    }
    const auto st = client->state();
    TEST_ASSERT(st.attempts >= 3, "periodic heartbeats sent");
    TEST_ASSERT(st.replies >= 3, "heartbeat replies recorded");
    TEST_ASSERT(server.world->find_cell_registration(42) != nullptr,
                "entry kept alive by heartbeats");

    // Heartbeats stop -> expired and removed; cell 7 (no heartbeat since the phase-1 re-registration) expires the same way --
    // the silenced and never-sent paths both fall to the expiry-window verdict
    client->stop();
    TEST_ASSERT(wait_until([&] {
                    return server.world->registered_cell_count() == 0;
                }, 3000),
                "all entries expired after heartbeats cease");
    TEST_ASSERT(server.world->find_cell_registration(7) == nullptr, "cell 7 expired");
    TEST_ASSERT(server.world->find_cell_registration(42) == nullptr, "cell 42 expired");

    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- space assignment: the World assignment face (962 push + exclusive claiming + client-side dedup) ----------
// Pool = WorldAppConfig.assignSpaces; policy = the first ready cell exclusively claims all unassigned
// pool Spaces (code 1/2 admission pushes the current assignment); later registrations do not re-assign -- rebalancing / reclamation / topology version
// follow L108. Source of truth for assertions: 962 frame contents + the World assignment table observation face + client listener dedup.

bool test_cell_space_assignment() {
    std::cout << "Running: test_cell_space_assignment..." << std::endl;
    WorldEnd server;
    server.config.assignSpaces = {{7, 0}, {8, 0}};
    TEST_ASSERT(server.start(116), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    std::map<std::uint64_t, SpaceAssignFrame> assigns;
    g_assigns = &assigns;

    // First registration: admission immediately pushes the current assignment (pool 7/8 -> this cell); frame contents asserted field by field
    CellEnd cell;
    TEST_ASSERT(dial_cell(server, cell), "cell dialed");
    RegisterReply r;
    TEST_ASSERT(register_roundtrip(cell, 9701, 21, 1, "127.0.0.1", 9201, 1, 10, 0, true, r),
                "register accepted");
    TEST_ASSERT(r.accepted && r.code == world_app::kCellRegisterAccepted,
                "first registration accepted");
    TEST_ASSERT(wait_until([&] {
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    return assigns.size() >= 2;
                }, 3000),
                "both pool spaces pushed");
    {
        std::lock_guard<std::mutex> lock(g_assigns_mutex);
        const auto it7 = assigns.find(7);
        const auto it8 = assigns.find(8);
        TEST_ASSERT(it7 != assigns.end() && it8 != assigns.end(),
                    "spaces 7 and 8 assigned");
        TEST_ASSERT(it7 != assigns.end() && it7->second.version == 1,
                    "assignment version 1");
        TEST_ASSERT(it7 != assigns.end() && it7->second.assigned_cell_id == 21,
                    "assigned to registering cell");
        TEST_ASSERT(it7 != assigns.end() && it7->second.management_epoch == 77,
                    "management epoch echoed");
        TEST_ASSERT(it7 != assigns.end() && it7->second.ready, "ready flagged");
    }
    TEST_ASSERT(server.world->assigned_space_count() == 2, "world assignment table");
    const auto* a7 = server.world->find_space_assignment(7);
    TEST_ASSERT(a7 != nullptr && a7->cell_id == 21 && a7->version == 1,
                "world assignment recorded");

    // Later registrations do not re-assign (exclusive claiming): 962 = the authoritative ownership view (refined by the L108 reclamation batch) --
    // the second cell receives a non-ownership marker (ready=0, owner still 21, version 1), not a
    // ready=1 assignment; World-side ownership unchanged
    CellEnd cell2;
    TEST_ASSERT(dial_cell(server, cell2, "cell-y"), "second cell dialed");
    TEST_ASSERT(register_roundtrip(cell2, 9702, 22, 1, "127.0.0.1", 9202, 1, 10, 0, true, r),
                "second register accepted");
    TEST_ASSERT(r.accepted && r.code == world_app::kCellRegisterAccepted,
                "second accepted (no spaces left)");
    TEST_ASSERT(wait_until([&] {
                    cell2.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    const auto it = assigns.find(7);
                    return it != assigns.end() && !it->second.ready
                           && it->second.assigned_cell_id == 21;
                }, 3000),
                "second cell sees not-owner marker");
    {
        std::lock_guard<std::mutex> lock(g_assigns_mutex);
        const auto it7 = assigns.find(7);
        const auto it8 = assigns.find(8);
        TEST_ASSERT(assigns.size() == 2, "no new assignments (pool fixed)");
        TEST_ASSERT(it7 != assigns.end() && !it7->second.ready
                        && it7->second.assigned_cell_id == 21,
                    "space 7 marker: not owner, owner 21");
        TEST_ASSERT(it8 != assigns.end() && !it8->second.ready,
                    "space 8 marker: not owner");
        TEST_ASSERT(it7 != assigns.end() && it7->second.version == 1,
                    "marker carries current version");
    }
    TEST_ASSERT(server.world->assigned_space_count() == 2, "table unchanged");
    a7 = server.world->find_space_assignment(7);
    TEST_ASSERT(a7 != nullptr && a7->cell_id == 21 && a7->version == 1,
                "ownership unchanged by second registration");

    // Same-epoch refresh (heartbeat path) -> re-push of the current assignment, version unchanged (the client dedups by version)
    TEST_ASSERT(register_roundtrip(cell, 9703, 21, 1, "127.0.0.1", 9201, 1, 10, 0, true, r),
                "refresh roundtrip");
    TEST_ASSERT(r.code == world_app::kCellRegisterAcceptedIdempotent,
                "refresh idempotent");
    {
        std::lock_guard<std::mutex> lock(g_assigns_mutex);
        const auto it7 = assigns.find(7);
        TEST_ASSERT(it7 != assigns.end() && it7->second.version == 1,
                    "refresh re-push keeps version");
    }

    g_assigns = nullptr;
    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- simulated input routed by space ownership (multi-cell batch) ----------
// Two pool Spaces are sharded by capability bits across two cells (7->21, 8->22); the 932 envelope carries routing hints
// (space_id/cell_id) uplinked from a gateway probe; World adjudicates the target cell by authoritative space ownership
// -- ownership first, cell hint second, no hint falls back to the first ready cell. Receiver assertions = forwarding destinations
// (the 932 receive counts of cell-a / cell-b) + the World assignment table observation face.

bool test_intent_routing_by_space() {
    std::cout << "Running: test_intent_routing_by_space..." << std::endl;
    WorldEnd server;
    // Capability-bit sharding: space 7 requires capability bit 0x1 (cell 21 has it), space 8 requires 0x2 (cell 22)
    server.config.assignSpaces = {{7, 0x1}, {8, 0x2}};
    TEST_ASSERT(server.start(117), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    std::map<std::uint64_t, SpaceAssignFrame> assigns;
    g_assigns = &assigns;

    RegisterReply r;

    // cell 21 (capability 0x1): ready, so it claims space 7 (8 needs 0x2, not qualified)
    CellEnd cell_a;
    TEST_ASSERT(dial_cell(server, cell_a, "cell-a"), "cell a dialed");
    TEST_ASSERT(register_roundtrip(cell_a, 9801, 21, 1, "127.0.0.1", 9201,
                                   0x1, 10, 0, true, r),
                "cell 21 registered");
    TEST_ASSERT(r.accepted, "cell 21 accepted");
    // cell 22 (capability 0x2): claims space 8
    CellEnd cell_b;
    TEST_ASSERT(dial_cell(server, cell_b, "cell-b"), "cell b dialed");
    TEST_ASSERT(register_roundtrip(cell_b, 9802, 22, 1, "127.0.0.1", 9202,
                                   0x2, 10, 0, true, r),
                "cell 22 registered");
    TEST_ASSERT(r.accepted, "cell 22 accepted");
    TEST_ASSERT(wait_until([&] {
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    return assigns.size() >= 2;
                }, 3000),
                "both pool spaces pushed");
    {
        const auto* a7 = server.world->find_space_assignment(7);
        const auto* a8 = server.world->find_space_assignment(8);
        TEST_ASSERT(a7 != nullptr && a7->cell_id == 21, "space 7 owned by cell 21");
        TEST_ASSERT(a8 != nullptr && a8->cell_id == 22, "space 8 owned by cell 22");
    }

    // Gateway probe: an unregistered third connection sends 932 (production form = the gateway uplinks via M1;
    // the 932 admission face does not look at the sender's registration state)
    CellEnd gw;
    TEST_ASSERT(dial_cell(server, gw, "gw-probe"), "gateway probe dialed");

    // Pack an intent envelope carrying routing hints (inner layer = a valid cell_entity_move)
    const auto pack_intent = [](std::uint64_t request_id, std::uint64_t space_hint,
                                std::uint64_t cell_hint) {
        std::vector<wire::FieldValue> f(9);
        f[0].integer = static_cast<std::int64_t>(request_id);
        f[1].integer = 77;  // session_id
        f[2].integer = 1001;  // entity_id
        f[3].real = 1.0f; f[4].real = 2.0f; f[5].real = 3.0f;
        f[6].real = 4.0f; f[7].real = 5.0f; f[8].real = 6.0f;
        std::vector<std::uint8_t> inner;
        (void)wire::encode_payload(id_of(MsgId::cell_entity_move), f, inner);
        trace::EnvelopeFields env{};
        env.message_type = trace::EnvelopeKind::EntityMethodCall;
        env.request_id = request_id;
        env.source_app = "gateway";
        env.target_app = "world";
        env.cell_id = cell_hint;
        env.space_id = space_hint;
        env.payload = wire::append_envelope(id_of(MsgId::cell_entity_move), inner);
        std::vector<std::uint8_t> packed;
        (void)trace::pack_envelope(env, packed);
        return packed;
    };

    // (1) Space-hint routing: space 7 -> cell 21 (cell_b receives zero)
    cell_a.envelope_count_clear();
    cell_b.envelope_count_clear();
    TEST_ASSERT(gw.send_envelope(pack_intent(101, 7, 0)),
                "space-7 routed intent sent");
    TEST_ASSERT(wait_until([&] {
                    gw.pump(); cell_a.pump(); cell_b.pump();
                    return cell_a.envelope_count() >= 1;
                }, 3000),
                "space 7 intent forwarded to owning cell 21");
    std::this_thread::sleep_for(200ms);
    gw.pump(); cell_a.pump(); cell_b.pump();
    TEST_ASSERT(cell_b.envelope_count() == 0, "space 7 not leaked to cell 22");

    // (2) Space-hint routing: space 8 -> cell 22 (cell_a receives zero)
    cell_a.envelope_count_clear();
    cell_b.envelope_count_clear();
    TEST_ASSERT(gw.send_envelope(pack_intent(102, 8, 0)),
                "space-8 routed intent sent");
    TEST_ASSERT(wait_until([&] {
                    gw.pump(); cell_a.pump(); cell_b.pump();
                    return cell_b.envelope_count() >= 1;
                }, 3000),
                "space 8 intent forwarded to owning cell 22");
    std::this_thread::sleep_for(200ms);
    gw.pump(); cell_a.pump(); cell_b.pump();
    TEST_ASSERT(cell_a.envelope_count() == 0, "space 8 not leaked to cell 21");

    // (3) Authoritative ownership beats the cell hint: space 8 + a late hint of cell 21 -> still routed to cell 22
    // (the gateway projection lags World ownership -- a late location projection must not mis-route)
    cell_a.envelope_count_clear();
    cell_b.envelope_count_clear();
    TEST_ASSERT(gw.send_envelope(pack_intent(103, 8, 21)),
                "stale-hint intent sent");
    TEST_ASSERT(wait_until([&] {
                    gw.pump(); cell_a.pump(); cell_b.pump();
                    return cell_b.envelope_count() >= 1;
                }, 3000),
                "authoritative owner wins over stale cell hint");
    std::this_thread::sleep_for(200ms);
    gw.pump(); cell_a.pump(); cell_b.pump();
    TEST_ASSERT(cell_a.envelope_count() == 0, "stale hint not followed");

    // (4) Out-of-pool space falls back to the cell hint: space 999 (unassigned) + cell 22 -> cell 22
    cell_a.envelope_count_clear();
    cell_b.envelope_count_clear();
    TEST_ASSERT(gw.send_envelope(pack_intent(104, 999, 22)),
                "unassigned-space hint intent sent");
    TEST_ASSERT(wait_until([&] {
                    gw.pump(); cell_a.pump(); cell_b.pump();
                    return cell_b.envelope_count() >= 1;
                }, 3000),
                "cell hint fallback routes to hinted cell");
    std::this_thread::sleep_for(200ms);
    gw.pump(); cell_a.pump(); cell_b.pump();
    TEST_ASSERT(cell_a.envelope_count() == 0, "fallback not to first cell");

    // (5) Forwarding fidelity: the hints the cell unpacks match what the gateway sent (envelope routing fields are not dropped)
    {
        std::uint64_t got_space = 0;
        std::uint64_t got_cell = 0;
        TEST_ASSERT(cell_b.last_envelope_hints(got_space, got_cell),
                    "cell 22 can unpack last envelope");
        // (4) The last delivery arrived at cell_b (space 999 / cell 22)
        TEST_ASSERT(got_space == 999 && got_cell == 22,
                    "routing hints carried verbatim to cell");
    }

    // (6) No hint falls back to the first ready cell: space 0 + cell 0 -> any ready cell (single-cell batch behavior;
    // with multiple cells, firstReadyCellPeer iterates an unordered table and picks the first -- both cells are ready,
    // so assert exactly one of them receives, without assuming which)
    cell_a.envelope_count_clear();
    cell_b.envelope_count_clear();
    TEST_ASSERT(gw.send_envelope(pack_intent(105, 0, 0)),
                "hintless intent sent");
    TEST_ASSERT(wait_until([&] {
                    gw.pump(); cell_a.pump(); cell_b.pump();
                    return cell_a.envelope_count() + cell_b.envelope_count() >= 1;
                }, 3000),
                "hintless intent falls back to a ready cell");
    std::this_thread::sleep_for(200ms);
    gw.pump(); cell_a.pump(); cell_b.pump();
    {
        const auto na = cell_a.envelope_count();
        const auto nb = cell_b.envelope_count();
        TEST_ASSERT((na == 1 && nb == 0) || (na == 0 && nb == 1),
                    "fallback targets exactly one ready cell");
    }

    g_assigns = nullptr;
    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- readiness/drain adjudication: no new Space claims, existing ownership preserved ----------

bool test_space_assignment_readiness() {
    std::cout << "Running: test_space_assignment_readiness..." << std::endl;
    WorldEnd server;
    server.config.assignSpaces = {{7, 0}, {8, 0}};
    TEST_ASSERT(server.start(119), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    std::map<std::uint64_t, SpaceAssignFrame> assigns;
    g_assigns = &assigns;

    RegisterReply r;

    // Unready cell: a live process is not an assignable one -- it claims no new Space and receives no ownership view
    CellEnd cell;
    TEST_ASSERT(dial_cell(server, cell, "cell-a"), "cell a dialed");
    TEST_ASSERT(
        register_roundtrip(cell, 9901, 41, 1, "127.0.0.1", 9207, 0, 5, 0, false, r),
        "unready register accepted");
    TEST_ASSERT(r.accepted, "unready cell accepted");
    std::this_thread::sleep_for(200ms);  // pump enough ticks: only an absent 962 can speak for "no claim"
    {
        std::lock_guard<std::mutex> lock(g_assigns_mutex);
        TEST_ASSERT(assigns.empty(), "unready cell claims nothing");
    }
    TEST_ASSERT(server.world->assigned_space_count() == 0, "no claim without ready");

    // Turning ready (same-epoch refresh = the heartbeat face): only then does the first claim happen
    TEST_ASSERT(
        register_roundtrip(cell, 9902, 41, 1, "127.0.0.1", 9207, 0, 5, 0, true, r),
        "ready refresh accepted");
    TEST_ASSERT(r.code == world_app::kCellRegisterAcceptedIdempotent,
                "ready refresh idempotent");
    TEST_ASSERT(wait_until([&] {
                    const auto* a7 = server.world->find_space_assignment(7);
                    return a7 != nullptr && a7->cell_id == 41 && a7->version == 1;
                }, 3000),
                "ready cell claims at version 1");
    TEST_ASSERT(wait_until([&] {
                    cell.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    const auto it = assigns.find(7);
                    return it != assigns.end() && it->second.ready
                           && it->second.assigned_cell_id == 41;
                }, 3000),
                "ready cell receives ownership push");
    {
        std::lock_guard<std::mutex> lock(g_assigns_mutex);
        TEST_ASSERT(assigns.size() == 2, "pool claimed at ready");
    }
    TEST_ASSERT(server.world->assigned_space_count() == 2, "world assignment table");
    const auto* a7 = server.world->find_space_assignment(7);
    TEST_ASSERT(a7 != nullptr && a7->cell_id == 41 && a7->version == 1
                    && a7->space_id == 7,
                "world assignment recorded");

    // Draining end: claims no new Space (existing ownership still refreshed; un-draining does not revoke ownership)
    TEST_ASSERT(
        register_roundtrip(cell, 9903, 41, 1, "127.0.0.1", 9207, 0, 5, 1, true, r),
        "draining refresh accepted");
    const auto* a8 = server.world->find_space_assignment(8);
    TEST_ASSERT(a8 != nullptr && a8->cell_id == 41 && a8->version == 1,
                "draining keeps ownership");

    // The high-load new cell has nothing to claim (pool full = it only receives revocation views)
    CellEnd cell2;
    TEST_ASSERT(dial_cell(server, cell2, "cell-b"), "cell b dialed");
    TEST_ASSERT(
        register_roundtrip(cell2, 9904, 42, 1, "127.0.0.1", 9208, 0, 90, 0, true, r),
        "high-load register accepted");
    TEST_ASSERT(wait_until([&] {
                    cell2.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    const auto it = assigns.find(7);
                    return it != assigns.end() && !it->second.ready
                           && it->second.assigned_cell_id == 41;
                }, 3000),
                "cell b sees retraction view");
    TEST_ASSERT(server.world->assigned_space_count() == 2, "table unchanged");

    // After A loses contact (stops sending heartbeats) B still has nothing to claim -- eligibility follows the self-reported face, not
    // whether World suspects otherwise (conservative face: rather assign nothing than hand a share to an uncontrolled end)
    const auto* a8b = server.world->find_space_assignment(8);
    TEST_ASSERT(a8b != nullptr && a8b->cell_id == 41, "no reclamation after silence");

    // Spaces owned by others yield only revocation markers; no migration, no re-assignment
    CellEnd cell3;
    TEST_ASSERT(dial_cell(server, cell3, "cell-c"), "cell c dialed");
    TEST_ASSERT(
        register_roundtrip(cell3, 9905, 43, 1, "127.0.0.1", 9209, 0, 1, 0, true, r),
        "low-load newcomer accepted");
    TEST_ASSERT(wait_until([&] {
                    cell3.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    const auto it = assigns.find(7);
                    return it != assigns.end() && !it->second.ready
                           && it->second.assigned_cell_id == 41
                           && it->second.version == 1;
                }, 3000),
                "retraction carries owner and version");
    const auto* a7b = server.world->find_space_assignment(7);
    TEST_ASSERT(a7b != nullptr && a7b->cell_id == 41 && a7b->version == 1,
                "ownership not migrated by low-load newcomer");

    g_assigns = nullptr;
    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- load adjudication: on the release face the lowest load wins, high load yields ----------

bool test_space_assignment_load_balance() {
    std::cout << "Running: test_space_assignment_load_balance..." << std::endl;
    WorldEnd server;
    server.config.assignSpaces = {{7, 0}, {8, 0}};
    // The expiry window must be far larger than the phase-1 sequence (A claims -> B/C dial + register + receive revocation frames): if
    // A expires and releases first within the window, the lowest-load C would reclaim Space 7 and overwrite the view B received into
    // owner=C/ready=1, so the revocation assertions never hold (false red seen under ASan). It must also be smaller than the
    // 3000ms expiry waits below.
    server.config.cellExpiryMs = 1500;
    TEST_ASSERT(server.start(120), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    std::map<std::uint64_t, SpaceAssignFrame> assigns;
    g_assigns = &assigns;

    RegisterReply r;

    // A is admitted first -> exclusive over the whole pool (no one to yield to)
    CellEnd cell_a;
    TEST_ASSERT(dial_cell(server, cell_a, "cell-a"), "cell a dialed");
    TEST_ASSERT(
        register_roundtrip(cell_a, 9911, 43, 1, "127.0.0.1", 9207, 0, 10, 0, true, r),
        "cell a registered");
    TEST_ASSERT(wait_until([&] {
                    const auto* a7 = server.world->find_space_assignment(7);
                    return a7 != nullptr && a7->cell_id == 43 && a7->version == 1;
                }, 3000),
                "cell a claims space 7");
    TEST_ASSERT(server.world->assigned_space_count() == 2, "cell a claims pool");

    // B / C arrive later: ownership held by others is not migrated; they only receive revocation views
    CellEnd cell_b;
    TEST_ASSERT(dial_cell(server, cell_b, "cell-b"), "cell b dialed");
    TEST_ASSERT(
        register_roundtrip(cell_b, 9912, 44, 1, "127.0.0.1", 9208, 0, 90, 0, true, r),
        "cell b registered");
    CellEnd cell_c;
    TEST_ASSERT(dial_cell(server, cell_c, "cell-c"), "cell c dialed");
    TEST_ASSERT(
        register_roundtrip(cell_c, 9913, 45, 1, "127.0.0.1", 9209, 0, 20, 0, true, r),
        "cell c registered");
    TEST_ASSERT(wait_until([&] {
                    cell_b.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    const auto it = assigns.find(7);
                    return it != assigns.end() && !it->second.ready
                           && it->second.assigned_cell_id == 43;
                }, 3000),
                "cell b sees retraction view");

    // A stops sending heartbeats -> expiry release (owner set to 0, version unchanged)
    TEST_ASSERT(wait_until([&] {
                    const auto* a7 = server.world->find_space_assignment(7);
                    return a7 != nullptr && a7->cell_id == 0;
                }, 3000),
                "cell a releases ownership");

    // B (load 90) refreshes: a lower-load candidate C (20) exists in the same window -> yields, does not claim
    TEST_ASSERT(
        register_roundtrip(cell_b, 9914, 44, 1, "127.0.0.1", 9208, 0, 90, 0, true, r),
        "cell b refresh accepted");
    TEST_ASSERT(r.code == world_app::kCellRegisterAcceptedIdempotent,
                "cell b still registered");
    const auto* a7b = server.world->find_space_assignment(7);
    TEST_ASSERT(a7b != nullptr && a7b->cell_id == 0, "cell b yields to lighter peer");
    const auto* a8b = server.world->find_space_assignment(8);
    TEST_ASSERT(a8b != nullptr && a8b->cell_id == 0, "pool still released");

    // C (load 20) refreshes: no lower-load candidate in the same window -> the lowest-load side reclaims (version advances to guard against
    // offline former-owner ABA)
    TEST_ASSERT(
        register_roundtrip(cell_c, 9915, 45, 1, "127.0.0.1", 9209, 0, 20, 0, true, r),
        "cell c refresh accepted");
    TEST_ASSERT(wait_until([&] {
                    const auto* a7c = server.world->find_space_assignment(7);
                    return a7c != nullptr && a7c->cell_id == 45 && a7c->version == 2;
                }, 3000),
                "lightest peer reclaims at version 2");
    TEST_ASSERT(wait_until([&] {
                    cell_c.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    const auto it = assigns.find(7);
                    return it != assigns.end() && it->second.ready
                           && it->second.assigned_cell_id == 45
                           && it->second.version == 2;
                }, 3000),
                "cell c receives ownership push at v2");
    TEST_ASSERT(server.world->assigned_space_count() == 2, "pool fully assigned");

    g_assigns = nullptr;
    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- capacity declaration adjudication: capability-bit requirements filter claiming eligibility; with no qualified candidate the Space stays in the pool unclaimed ----------

bool test_space_assignment_capability_filter() {
    std::cout << "Running: test_space_assignment_capability_filter..." << std::endl;
    WorldEnd server;
    // Pool: Space 7 requires capability bit 1, Space 8 bit 2, Space 9 bit 4 (no cell
    // declares bit 4 = no qualified candidate in the whole pool; must not scrape by onto an unqualified cell)
    server.config.assignSpaces = {{7, 1}, {8, 2}, {9, 4}};
    // The expiry window must be far larger than the phase-1 sequence (A/B claim in turn, and A must still hold
    // Space 7 while C registers): if A expires and releases first within the window, the holding-stability assertions never hold (false red
    // seen under ASan). It must also be smaller than the 3000ms expiry waits below.
    server.config.cellExpiryMs = 1500;
    TEST_ASSERT(server.start(120), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;

    RegisterReply r;

    // A (capability 1, load 50) admitted first: claims only the Space 7 it can cover
    CellEnd cell_a;
    TEST_ASSERT(dial_cell(server, cell_a, "cell-a"), "cell a dialed");
    TEST_ASSERT(
        register_roundtrip(cell_a, 9921, 51, 1, "127.0.0.1", 9211, 1, 50, 0, true, r),
        "cell a registered");
    TEST_ASSERT(wait_until([&] {
                    const auto* a7 = server.world->find_space_assignment(7);
                    return a7 != nullptr && a7->cell_id == 51 && a7->version == 1;
                }, 3000),
                "cell a claims its only capable space");
    const auto* a8 = server.world->find_space_assignment(8);
    TEST_ASSERT(a8 == nullptr || a8->cell_id == 0,
                "incapable cell does not claim space 8");
    TEST_ASSERT(server.world->find_space_assignment(9) == nullptr,
                "space 9 unclaimed while nobody declares capability 4");

    // B (capability 2, load 10): claims Space 8; the lower load does not justify snatching A's 7 (no re-assignment)
    CellEnd cell_b;
    TEST_ASSERT(dial_cell(server, cell_b, "cell-b"), "cell b dialed");
    TEST_ASSERT(
        register_roundtrip(cell_b, 9922, 52, 1, "127.0.0.1", 9212, 2, 10, 0, true, r),
        "cell b registered");
    TEST_ASSERT(wait_until([&] {
                    const auto* b8 = server.world->find_space_assignment(8);
                    return b8 != nullptr && b8->cell_id == 52 && b8->version == 1;
                }, 3000),
                "cell b claims its capable space");
    const auto* a7b = server.world->find_space_assignment(7);
    TEST_ASSERT(a7b != nullptr && a7b->cell_id == 51,
                "lighter peer does not reassign an owned space");

    // C (capability 0 = undeclared, load 0): cannot cover any non-zero requirement -> claims not a single Space
    CellEnd cell_c;
    TEST_ASSERT(dial_cell(server, cell_c, "cell-c"), "cell c dialed");
    TEST_ASSERT(
        register_roundtrip(cell_c, 9923, 53, 1, "127.0.0.1", 9213, 0, 0, 0, true, r),
        "cell c registered");
    TEST_ASSERT(wait_until([&] {
                    const auto* a7c = server.world->find_space_assignment(7);
                    return a7c != nullptr && a7c->cell_id == 51;
                }, 3000),
                "owner stable while an undeclared cell waits");
    TEST_ASSERT(server.world->assigned_space_count() == 2,
                "only capable spaces got table entries");

    // A stops sending heartbeats -> Space 7 expires and releases; B (capability 2, load 10) refreshes: lower load but
    // insufficient capability -> no snatch. The yield target must also be qualified, or a qualified party would hand ownership to an unqualified one and
    // the Space would sit idle forever
    TEST_ASSERT(wait_until([&] {
                    const auto* a7r = server.world->find_space_assignment(7);
                    return a7r != nullptr && a7r->cell_id == 0;
                }, 3000),
                "cell a releases space 7");
    TEST_ASSERT(
        register_roundtrip(cell_b, 9924, 52, 1, "127.0.0.1", 9212, 2, 10, 0, true, r),
        "cell b refresh accepted");
    const auto* a7r2 = server.world->find_space_assignment(7);
    TEST_ASSERT(a7r2 != nullptr && a7r2->cell_id == 0,
                "lighter but incapable peer does not steal space 7");

    // D (capability 3 = bits 1|2, load 1): the only qualified candidate for 7 -> reclaims (version advances)
    CellEnd cell_d;
    TEST_ASSERT(dial_cell(server, cell_d, "cell-d"), "cell d dialed");
    TEST_ASSERT(
        register_roundtrip(cell_d, 9925, 54, 1, "127.0.0.1", 9214, 3, 1, 0, true, r),
        "cell d registered");
    TEST_ASSERT(wait_until([&] {
                    const auto* d7 = server.world->find_space_assignment(7);
                    return d7 != nullptr && d7->cell_id == 54 && d7->version == 2;
                }, 3000),
                "only capable peer reclaims at version 2");
    const auto* d8 = server.world->find_space_assignment(8);
    TEST_ASSERT(d8 != nullptr && d8->cell_id == 52 && d8->version == 1,
                "space 8 stays with b across d's registration");
    TEST_ASSERT(server.world->find_space_assignment(9) == nullptr,
                "space 9 still unclaimed by anyone");

    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- version/compat adjudication: a compat projection mismatch or undeclared (0) rejects with code 5, no registration ----------

bool test_cell_register_compat_adjudication() {
    std::cout << "Running: test_cell_register_compat_adjudication..." << std::endl;
    WorldEnd server;
    TEST_ASSERT(server.start(129), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    CellEnd cell;
    TEST_ASSERT(dial_cell(server, cell), "cell dialed");

    const std::int64_t want = world_app::contract_compat_projection();
    RegisterReply r;

    // Projection mismatch (older/foreign-version process): explicit rejection code 5, no registration
    TEST_ASSERT(
        register_roundtrip(cell, 9941, 61, 1, "127.0.0.1", 9215, 1, 10, 0, true, r,
                           want + 1),
        "wrong-compat reply arrived");
    TEST_ASSERT(!r.accepted, "wrong compat rejected");
    TEST_ASSERT(r.code == world_app::kCellRegisterRejectedIncompatible,
                "wrong compat code 5");
    TEST_ASSERT(r.detail.find("incompatible") != std::string::npos,
                "incompatible detail");
    TEST_ASSERT(server.world->registered_cell_count() == 0, "no registration");

    // Undeclared (0 = unverifiable): also rejected code 5 (bare frames / foreign implementations must not be admitted on faith)
    TEST_ASSERT(
        register_roundtrip(cell, 9942, 61, 1, "127.0.0.1", 9215, 1, 10, 0, true, r, 0),
        "undeclared-compat reply arrived");
    TEST_ASSERT(!r.accepted, "undeclared compat rejected");
    TEST_ASSERT(r.code == world_app::kCellRegisterRejectedIncompatible,
                "undeclared compat code 5");
    TEST_ASSERT(server.world->registered_cell_count() == 0, "still no registration");

    // Projection matches: admitted + the registration keeps the declared value (observation face)
    TEST_ASSERT(
        register_roundtrip(cell, 9943, 61, 1, "127.0.0.1", 9215, 1, 10, 0, true, r),
        "matching-compat reply arrived");
    TEST_ASSERT(r.accepted && r.code == world_app::kCellRegisterAccepted,
                "matching compat accepted");
    const auto* reg = server.world->find_cell_registration(61);
    TEST_ASSERT(reg != nullptr, "registration recorded");
    TEST_ASSERT(reg != nullptr && reg->compat == want, "compat declared value kept");

    // Same-epoch idempotent refresh (same projection): code 2, the registered compat projection unchanged
    TEST_ASSERT(
        register_roundtrip(cell, 9944, 61, 1, "127.0.0.1", 9215, 1, 55, 1, false, r),
        "idempotent reply arrived");
    TEST_ASSERT(r.accepted && r.code == world_app::kCellRegisterAcceptedIdempotent,
                "same-epoch idempotent");
    reg = server.world->find_cell_registration(61);
    TEST_ASSERT(reg != nullptr && reg->compat == want, "compat unchanged on refresh");

    // Epoch adjudication precedes compat adjudication: a stale epoch (code 3) wins over code 5 via the self-freeze semantics
    TEST_ASSERT(
        register_roundtrip(cell, 9945, 62, 5, "127.0.0.1", 9216, 1, 10, 0, true, r),
        "cell 62 first epoch accepted");
    TEST_ASSERT(r.accepted && r.code == world_app::kCellRegisterAccepted,
                "cell 62 registered at epoch 5");
    TEST_ASSERT(
        register_roundtrip(cell, 9946, 62, 3, "127.0.0.1", 9216, 1, 10, 0, true, r,
                           want + 1),
        "stale wrong-compat reply arrived");
    TEST_ASSERT(!r.accepted, "stale epoch rejected even with wrong compat");
    TEST_ASSERT(r.code == world_app::kCellRegisterRejectedStaleEpoch,
                "stale epoch preempts compat code 5");
    reg = server.world->find_cell_registration(62);
    TEST_ASSERT(reg != nullptr && reg->start_epoch == 5,
                "registration not downgraded by stale wrong-compat request");

    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// L109 credential face: when World config.registerToken is non-empty, the credential a cell reports
// must match byte-identically to be admitted (wrong credential / no proof = code 6); an empty config = auth off (any value
// is accepted). Credentials never land in publicly readable logs (detail carries only a boolean face).
bool test_cell_register_credential() {
    std::cout << "Running: test_cell_register_credential..." << std::endl;
    WorldEnd server;
    server.config.registerToken = "spawn-secret-1";
    TEST_ASSERT(server.start(130), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    CellEnd cell;
    TEST_ASSERT(dial_cell(server, cell), "cell dialed");
    RegisterReply r;

    // No proof (empty credential, non-empty World config): rejected code 6, no registration
    TEST_ASSERT(
        register_roundtrip(cell, 9951, 71, 1, "127.0.0.1", 9221, 1, 10, 0, true, r),
        "missing-credential reply arrived");
    TEST_ASSERT(!r.accepted, "missing credential rejected");
    TEST_ASSERT(r.code == world_app::kCellRegisterRejectedCredential,
                "missing credential code 6");
    TEST_ASSERT(server.world->registered_cell_count() == 0, "no registration");

    // Wrong credential: rejected code 6, no registration
    TEST_ASSERT(
        register_roundtrip(cell, 9952, 71, 1, "127.0.0.1", 9221, 1, 10, 0, true, r,
                           world_app::contract_compat_projection(), "wrong-secret"),
        "wrong-credential reply arrived");
    TEST_ASSERT(!r.accepted, "wrong credential rejected");
    TEST_ASSERT(r.code == world_app::kCellRegisterRejectedCredential,
                "wrong credential code 6");
    TEST_ASSERT(server.world->registered_cell_count() == 0, "still no registration");

    // Matching credential: admitted code 1, registered
    TEST_ASSERT(
        register_roundtrip(cell, 9953, 71, 1, "127.0.0.1", 9221, 1, 10, 0, true, r,
                           world_app::contract_compat_projection(), "spawn-secret-1"),
        "matching-credential reply arrived");
    TEST_ASSERT(r.accepted && r.code == world_app::kCellRegisterAccepted,
                "matching credential accepted");
    TEST_ASSERT(server.world->registered_cell_count() == 1, "registration recorded");

    // Auth off (World has no token configured): any credential value is fine (including empty)
    server.stop();
    g_replies = nullptr;
    WorldEnd server2;
    TEST_ASSERT(server2.start(131), "auth-off world started");
    CellEnd cell2;
    TEST_ASSERT(dial_cell(server2, cell2), "auth-off cell dialed");
    std::map<std::uint64_t, RegisterReply> replies2;
    g_replies = &replies2;
    RegisterReply r2;
    TEST_ASSERT(
        register_roundtrip(cell2, 9954, 72, 1, "127.0.0.1", 9222, 1, 10, 0, true, r2,
                           world_app::contract_compat_projection(), ""),
        "auth-off reply arrived");
    TEST_ASSERT(r2.accepted, "auth-off accepts empty credential");
    TEST_ASSERT(
        register_roundtrip(cell2, 9955, 73, 1, "127.0.0.1", 9223, 1, 10, 0, true, r2,
                           world_app::contract_compat_projection(), "any"),
        "auth-off any-credential reply arrived");
    TEST_ASSERT(r2.accepted, "auth-off accepts any credential");

    g_replies = nullptr;
    server2.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Credential face close-out (L109): 960 wire-format backward compatibility + credential adjudication order + self-freeze semantics.
// 1) A legacy 10-field frame (no credential) is admitted on a newer World under the old projection -- the decode
// layer no longer silently drops it (findings close-out: an old cell is not rejected because a field was added; compat adjudication is declared explicitly by
// compatWhitelist).
// 2) Credential adjudication precedes epoch/compat adjudication: probes without or with a wrong credential always get code 6, leaking nothing about whether that
// cell_id is registered or about its start epoch (audit close-out -- the code 3/detail oracle).
// A stale-epoch executor whose credential expired/rotated still self-freezes after code 6 (code 6 shares the freeze
// conditions with 3/5), so isolation semantics are not lost to the credential check running first.
// 3) code 6 (credential mismatch) triggers cell-side self-freeze (same contract as code 3/5).
bool test_cell_register_credential_compat_legacy() {
    std::cout << "Running: test_cell_register_credential_compat_legacy..."
              << std::endl;
    WorldEnd server;
    server.config.registerToken = "spawn-secret-1";
    TEST_ASSERT(server.start(133), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    CellEnd cell;
    TEST_ASSERT(dial_cell(server, cell), "cell dialed");
    RegisterReply r;

    // Legacy 10-field frame + auth off (no token configured): admitted and registered (credential treated as empty).
    // This test's server has a token configured, so first verify legacy frame + auth on -> code 6 (no proof).
    TEST_ASSERT(
        cell.send_register_legacy_10(9960, 91, 1, "127.0.0.1", 9241, 1,
                                     world_app::contract_compat_projection(),
                                     10, 0, true),
        "legacy 10-field frame sent");
    // Auth on: the legacy frame's credential is empty -> code 6 (not silently dropped, explicitly rejected)
    {
        bool arrived = false;
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(5000);
        while (std::chrono::steady_clock::now() < deadline) {
            cell.pump();
            std::lock_guard<std::mutex> lock(g_replies_mutex);
            const auto it = replies.find(9960);
            if (it != replies.end()) {
                r = it->second;
                arrived = true;
                break;
            }
            std::this_thread::sleep_for(10ms);
        }
        TEST_ASSERT(arrived, "legacy 10-field reply arrived");
    }
    TEST_ASSERT(!r.accepted, "legacy frame rejected when auth on");
    TEST_ASSERT(r.code == world_app::kCellRegisterRejectedCredential,
                "legacy frame code 6 (missing credential)");
    TEST_ASSERT(server.world->registered_cell_count() == 0, "no registration");

    // Credential adjudication precedes epoch adjudication: register first (high epoch), then re-register with a stale epoch + wrong credential ->
    // always code 6 (leaks neither the registered high epoch nor the registration state).
    TEST_ASSERT(
        register_roundtrip(cell, 9961, 92, 5, "127.0.0.1", 9242, 1, 10, 0, true, r,
                           world_app::contract_compat_projection(), "spawn-secret-1"),
        "high-epoch valid credential accepted");
    TEST_ASSERT(r.accepted, "high epoch accepted");
    TEST_ASSERT(
        register_roundtrip(cell, 9962, 92, 3, "127.0.0.1", 9243, 1, 10, 0, true, r,
                           world_app::contract_compat_projection(), "wrong-secret"),
        "stale-epoch wrong-credential reply arrived");
    TEST_ASSERT(!r.accepted, "stale epoch rejected");
    TEST_ASSERT(r.code == world_app::kCellRegisterRejectedCredential,
                "wrong credential preempts stale epoch (no state oracle)");
    TEST_ASSERT(r.detail.find("epoch") == std::string::npos,
                "credential reject detail leaks no epoch/registration state");
    const auto* reg = server.world->find_cell_registration(92);
    TEST_ASSERT(reg != nullptr && reg->start_epoch == 5, "epoch not downgraded");

    // code 6 self-freeze (cell side): a separate client with a wrong credential -> the freeze listener fires.
    server.stop();
    g_replies = nullptr;
    WorldEnd server3;
    server3.config.registerToken = "spawn-secret-1";
    TEST_ASSERT(server3.start(134), "world restarted with token");
    world_app::CellRegisterConfig cfg;
    cfg.world_host = "127.0.0.1";
    cfg.world_port = server3.world->m1Link().listenPort();
    cfg.cell_id = 93;
    cfg.advertise_host = "127.0.0.1";
    cfg.advertise_port = 8807;
    cfg.start_epoch = 1;
    cfg.route_json = kRouteJson;
    cfg.heartbeat_ms = 40;
    cfg.credential = "wrong-secret";
    std::atomic<int> freeze_fires = 0;
    std::atomic<int> adjud_rejects = 0;
    auto client = world_app::makeCellRegisterClient(cfg);
    client->set_link_freeze_listener([&](world_app::LinkFreezeReason reason) {
        ++freeze_fires;
        if (reason == world_app::LinkFreezeReason::kAdjudicationRejected) {
            ++adjud_rejects;
        }
    });
    TEST_ASSERT(client->start(), "credential-reject client started");
    TEST_ASSERT(wait_until([&] {
                    client->pump(now_ms());
                    return freeze_fires.load() >= 1;
                }, 5000),
                "freeze fired on credential rejection");
    TEST_ASSERT(adjud_rejects == 1, "reason = adjudication rejected (code 6)");
    TEST_ASSERT(client->state().frozen, "frozen state visible");
    TEST_ASSERT(client->state().code == world_app::kCellRegisterRejectedCredential,
                "code 6 recorded");
    client->stop();
    server3.stop();

    // Legacy 10-field frame + auth off (no token configured): admitted and registered (credential treated as empty).
    // Proves the decode layer no longer silently drops legacy frames -- an old cell can register on a newer World,
    // with compat adjudication gated explicitly by the compat projection (here = this process's projection).
    WorldEnd server4;
    TEST_ASSERT(server4.start(135), "auth-off world started");
    std::map<std::uint64_t, RegisterReply> replies4;
    g_replies = &replies4;
    CellEnd cell4;
    TEST_ASSERT(dial_cell(server4, cell4), "auth-off cell dialed");
    RegisterReply r4;
    TEST_ASSERT(
        cell4.send_register_legacy_10(9963, 94, 1, "127.0.0.1", 9244, 1,
                                      world_app::contract_compat_projection(),
                                      10, 0, true),
        "legacy 10-field frame sent (auth off)");
    {
        bool arrived4 = false;
        const auto deadline4 = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(5000);
        while (std::chrono::steady_clock::now() < deadline4) {
            cell4.pump();
            std::lock_guard<std::mutex> lock(g_replies_mutex);
            const auto it = replies4.find(9963);
            if (it != replies4.end()) {
                r4 = it->second;
                arrived4 = true;
                break;
            }
            std::this_thread::sleep_for(10ms);
        }
        TEST_ASSERT(arrived4, "legacy 10-field reply arrived (auth off)");
    }
    TEST_ASSERT(r4.accepted, "legacy 10-field accepted when auth off");
    const auto* reg4 = server4.world->find_cell_registration(94);
    TEST_ASSERT(reg4 != nullptr && reg4->start_epoch == 1, "legacy frame recorded");
    g_replies = nullptr;
    server4.stop();

    std::cout << "  PASSED" << std::endl;
    return true;
}

// L109 compat-range whitelist: when World config.compatWhitelist is non-empty, a cell's declared
// compat is admitted only if it falls inside "this process's projection union the whitelist"; empty = this process's projection only (status quo).
bool test_cell_register_compat_whitelist() {
    std::cout << "Running: test_cell_register_compat_whitelist..." << std::endl;
    WorldEnd server;
    const std::int64_t projection = world_app::contract_compat_projection();
    // The whitelist holds one legacy projection (not this process's projection)
    const std::int64_t legacy = projection + 1000;
    server.config.compatWhitelist = {legacy};
    TEST_ASSERT(server.start(132), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    CellEnd cell;
    TEST_ASSERT(dial_cell(server, cell), "cell dialed");
    RegisterReply r;

    // Outside the whitelist (neither this process's projection nor whitelisted): rejected code 5
    TEST_ASSERT(
        register_roundtrip(cell, 9961, 81, 1, "127.0.0.1", 9231, 1, 10, 0, true, r,
                           projection + 2000),
        "outside-whitelist reply arrived");
    TEST_ASSERT(!r.accepted, "outside whitelist rejected");
    TEST_ASSERT(r.code == world_app::kCellRegisterRejectedIncompatible,
                "outside whitelist code 5");
    TEST_ASSERT(server.world->registered_cell_count() == 0, "no registration");

    // Inside the whitelist (legacy projection): admitted, registration keeps the declared value
    TEST_ASSERT(
        register_roundtrip(cell, 9962, 81, 1, "127.0.0.1", 9231, 1, 10, 0, true, r,
                           legacy),
        "whitelist reply arrived");
    TEST_ASSERT(r.accepted, "whitelist compat accepted");
    const auto* reg = server.world->find_cell_registration(81);
    TEST_ASSERT(reg != nullptr && reg->compat == legacy, "legacy compat recorded");

    // This process's projection is still admitted (the whitelist is a union, not a replacement)
    TEST_ASSERT(
        register_roundtrip(cell, 9963, 82, 1, "127.0.0.1", 9232, 1, 10, 0, true, r,
                           projection),
        "projection reply arrived");
    TEST_ASSERT(r.accepted && r.code == world_app::kCellRegisterAccepted,
                "projection still accepted");

    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- retire orchestration: a World-unilateral retire intent stops claiming and returns ownership to the pool; cancellable ----------

bool test_cell_retire_and_reclaim() {
    std::cout << "Running: test_cell_retire_and_reclaim..." << std::endl;
    WorldEnd server;
    server.config.assignSpaces = {{7, 0}, {8, 0}};
    TEST_ASSERT(server.start(121), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    std::map<std::uint64_t, SpaceAssignFrame> assigns;
    g_assigns = &assigns;

    RegisterReply r;

    // A (cell 51, load 10) admitted first, exclusive over the whole pool
    CellEnd cell_a;
    TEST_ASSERT(dial_cell(server, cell_a, "cell-a"), "cell a dialed");
    TEST_ASSERT(
        register_roundtrip(cell_a, 9931, 51, 1, "127.0.0.1", 9207, 0, 10, 0, true, r),
        "cell a registered");
    TEST_ASSERT(wait_until([&] {
                    const auto* a7 = server.world->find_space_assignment(7);
                    return a7 != nullptr && a7->cell_id == 51 && a7->version == 1;
                }, 3000),
                "cell a claims space 7");
    TEST_ASSERT(server.world->assigned_space_count() == 2, "cell a claims pool");

    // Retiring an unknown cell = miss (surfaced on the management face, not a silent success)
    TEST_ASSERT(!server.world->beginCellRetire(999), "unknown retire refused");

    // Retire A: sets the World-unilateral intent + returns its owned Spaces to the pool (owner zeroed, version unchanged)
    TEST_ASSERT(server.world->beginCellRetire(51), "retire hit");
    const auto* reg51 = server.world->find_cell_registration(51);
    TEST_ASSERT(reg51 != nullptr && reg51->retire, "retire flag recorded");
    TEST_ASSERT(server.world->retired_cell_count() == 1, "one retired cell");
    const auto* a7 = server.world->find_space_assignment(7);
    TEST_ASSERT(a7 != nullptr && a7->cell_id == 0 && a7->version == 1,
                "retire releases ownership, version kept");
    const auto* a8 = server.world->find_space_assignment(8);
    TEST_ASSERT(a8 != nullptr && a8->cell_id == 0, "whole pool released");

    // B (cell 52, load 50) reclaims: A has the lower load but is retired and does not join the yield adjudication
    // (yielding to a retired end that will never settle would idle the Space forever)
    CellEnd cell_b;
    TEST_ASSERT(dial_cell(server, cell_b, "cell-b"), "cell b dialed");
    TEST_ASSERT(
        register_roundtrip(cell_b, 9932, 52, 1, "127.0.0.1", 9208, 0, 50, 0, true, r),
        "cell b registered");
    TEST_ASSERT(wait_until([&] {
                    const auto* a7b = server.world->find_space_assignment(7);
                    return a7b != nullptr && a7b->cell_id == 52
                           && a7b->version == 2;
                }, 3000),
                "higher-load peer reclaims from retired peer");
    TEST_ASSERT(server.world->assigned_space_count() == 2, "pool re-assigned");
    TEST_ASSERT(wait_until([&] {
                    cell_b.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    const auto it = assigns.find(7);
                    return it != assigns.end() && it->second.ready
                           && it->second.assigned_cell_id == 52
                           && it->second.version == 2;
                }, 3000),
                "cell b receives ownership push at v2");

    // A stays registered and keeps heartbeating: it receives the revocation view (owner B, version advanced) and does not snatch back the reclaimed Space
    TEST_ASSERT(
        register_roundtrip(cell_a, 9933, 51, 1, "127.0.0.1", 9207, 0, 10, 0, true, r),
        "retired cell heartbeat accepted");
    TEST_ASSERT(r.code == world_app::kCellRegisterAcceptedIdempotent,
                "retired heartbeat idempotent");
    TEST_ASSERT(wait_until([&] {
                    cell_a.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    const auto it = assigns.find(7);
                    return it != assigns.end() && !it->second.ready
                           && it->second.assigned_cell_id == 52
                           && it->second.version == 2;
                }, 3000),
                "retired cell converges to revocation view");
    const auto* a7c = server.world->find_space_assignment(7);
    TEST_ASSERT(a7c != nullptr && a7c->cell_id == 52 && a7c->version == 2,
                "retired cell did not reclaim");

    // Retire B then cancel: ownership stays released; clearing the intent restores eligibility (version keeps advancing)
    TEST_ASSERT(server.world->beginCellRetire(52), "cell b retired");
    const auto* a7d = server.world->find_space_assignment(7);
    TEST_ASSERT(a7d != nullptr && a7d->cell_id == 0, "cell b spaces released");
    TEST_ASSERT(server.world->cancelCellRetire(52), "cell b retire cancelled");
    const auto* reg52 = server.world->find_cell_registration(52);
    TEST_ASSERT(reg52 != nullptr && !reg52->retire, "retire flag cleared");
    TEST_ASSERT(server.world->retired_cell_count() == 1, "only cell a retired");
    TEST_ASSERT(wait_until([&] {
                    const auto* a7e = server.world->find_space_assignment(7);
                    return a7e != nullptr && a7e->cell_id == 52
                           && a7e->version == 3;
                }, 3000),
                "cancelled cell reclaims at v3");

    // A cancels its retire too and regains eligibility: Spaces already owned by others are not migrated or re-assigned
    TEST_ASSERT(server.world->cancelCellRetire(51), "cell a retire cancelled");
    TEST_ASSERT(server.world->retired_cell_count() == 0, "no retired cells left");
    TEST_ASSERT(
        register_roundtrip(cell_a, 9934, 51, 1, "127.0.0.1", 9207, 0, 10, 0, true, r),
        "restored cell heartbeat accepted");
    const auto* a7f = server.world->find_space_assignment(7);
    TEST_ASSERT(a7f != nullptr && a7f->cell_id == 52 && a7f->version == 3,
                "no migration of others' ownership");
    TEST_ASSERT(server.world->assigned_space_count() == 2, "pool intact");

    g_assigns = nullptr;
    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- retire management command face (963->966): command admission/rejection and intent cancellation ----------

bool test_cell_retire_management_command() {
    std::cout << "Running: test_cell_retire_management_command..." << std::endl;
    WorldEnd server;
    server.config.assignSpaces = {{7, 0}, {8, 0}};
    TEST_ASSERT(server.start(122), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    std::map<std::uint64_t, RetireReply> retire_replies;
    g_retire_replies = &retire_replies;

    RegisterReply reg;
    RetireReply r;
    CellEnd cell;
    TEST_ASSERT(dial_cell(server, cell, "cell-rt"), "retire cell dialed");
    TEST_ASSERT(
        register_roundtrip(cell, 9951, 51, 1, "127.0.0.1", 9207, 0, 10, 0, true, reg),
        "cell registered");

    // Miss precondition: an unregistered target = explicit miss (ops uses this to tell whether the command target was mistyped)
    TEST_ASSERT(retire_roundtrip(cell, 9952, 1, 999, r), "miss reply delivered");
    TEST_ASSERT(!r.accepted && r.code == world_app::kCellRetireRejectedUnknownCell,
                "miss code");
    TEST_ASSERT(r.detail.find("not registered") != std::string::npos, "miss detail");

    // Request validity first: cell_id = 0 and an unknown op are both rejected, and the table is untouched
    TEST_ASSERT(retire_roundtrip(cell, 9953, 1, 0, r), "invalid cell_id reply");
    TEST_ASSERT(!r.accepted && r.code == world_app::kCellRetireRejectedInvalid,
                "invalid cell_id code");
    TEST_ASSERT(retire_roundtrip(cell, 9954, 7, 51, r), "unknown op reply");
    TEST_ASSERT(!r.accepted && r.code == world_app::kCellRetireRejectedInvalid,
                "unknown op code");
    TEST_ASSERT(r.detail.find("unknown op") != std::string::npos, "unknown op detail");
    TEST_ASSERT(server.world->retired_cell_count() == 0,
                "no intent set by rejections");

    // begin hit: intent set + owned Spaces returned to the pool; 966 echoes back the confirmed facts (epoch / target)
    TEST_ASSERT(retire_roundtrip(cell, 9955, 1, 51, r), "begin reply delivered");
    TEST_ASSERT(r.accepted, "begin accepted");
    TEST_ASSERT(r.code == world_app::kCellRetireBegun, "begin code");
    TEST_ASSERT(r.cell_id == 51, "begin cell id echoed");
    TEST_ASSERT(r.management_epoch == 77, "begin management epoch echoed");
    TEST_ASSERT(r.detail.find("released") != std::string::npos, "begin detail");
    const auto* reg51 = server.world->find_cell_registration(51);
    TEST_ASSERT(reg51 != nullptr && reg51->retire, "retire intent recorded");
    const auto* a7 = server.world->find_space_assignment(7);
    TEST_ASSERT(a7 != nullptr && a7->cell_id == 0 && a7->version == 1,
                "begin releases ownership, version kept");

    // cancel hit: only clears the intent, does not take back Spaces already taken over by others -- in this example nobody took over, so the eligible
    // owner reclaims with this push (version +1); the cancellation itself migrates and re-assigns nothing.
    TEST_ASSERT(retire_roundtrip(cell, 9956, 2, 51, r), "cancel reply delivered");
    TEST_ASSERT(r.accepted && r.code == world_app::kCellRetireCancelled, "cancel code");
    TEST_ASSERT(r.cell_id == 51, "cancel cell id echoed");
    TEST_ASSERT(reg51 != nullptr && !reg51->retire, "retire intent cleared");
    TEST_ASSERT(server.world->retired_cell_count() == 0, "no retired cells");
    TEST_ASSERT(
        wait_until([&] {
            const auto* a7x = server.world->find_space_assignment(7);
            return a7x != nullptr && a7x->cell_id == 51 && a7x->version == 2;
        }, 3000),
        "cancelled cell reclaims own pool at v2");
    TEST_ASSERT(retire_roundtrip(cell, 9957, 2, 999, r), "cancel miss reply");
    TEST_ASSERT(!r.accepted && r.code == world_app::kCellRetireRejectedUnknownCell,
                "cancel miss code");

    // request_id = 0 reserved: the peer does not correlate it and stays silent (timeout judges failure)
    TEST_ASSERT(cell.send_retire(0, 1, 51), "reserved request id sent");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (std::chrono::steady_clock::now() < deadline) {
        cell.pump();
        std::this_thread::sleep_for(10ms);
    }
    {
        std::lock_guard<std::mutex> lock(g_retire_replies_mutex);
        TEST_ASSERT(g_retire_replies->find(0) == g_retire_replies->end(),
                    "reserved request id not echoed");
    }

    // Truncated frame = rejection (it is not an admission and does not count as a failure face; only the counter surfaces it)
    const auto rejected_before = server.world->m1Link().rejectedFrames();
    TEST_ASSERT(cell.send_truncated_retire(9958), "truncated sent");
    TEST_ASSERT(
        wait_until([&] {
            cell.pump();
            return server.world->m1Link().rejectedFrames() > rejected_before;
        }, 3000),
        "truncated counted as rejected");

    g_retire_replies = nullptr;
    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- production client: 962 listener dedup (no repeated fire while the version does not advance) ----------

bool test_production_client_space_assign_listener() {
    std::cout << "Running: test_production_client_space_assign_listener..." << std::endl;
    WorldEnd server;
    server.config.assignSpaces = {{7, 0}, {8, 0}};
    TEST_ASSERT(server.start(117), "world started with M1 port");

    world_app::CellRegisterConfig cfg;
    cfg.world_host = "127.0.0.1";
    cfg.world_port = server.world->m1Link().listenPort();
    cfg.cell_id = 31;
    cfg.advertise_host = "127.0.0.1";
    cfg.advertise_port = 8802;
    cfg.start_epoch = 9;
    cfg.route_json = kRouteJson;
    cfg.heartbeat_ms = 40;
    auto client = world_app::makeCellRegisterClient(cfg);

    std::mutex m;
    std::vector<world_app::SpaceAssignRecord> fired;
    client->setSpaceAssignListener([&](const world_app::SpaceAssignRecord& rec) {
        std::lock_guard<std::mutex> lock(m);
        fired.push_back(rec);
    });
    TEST_ASSERT(client->start(), "client started");
    TEST_ASSERT(wait_until([&] {
                    client->pump(now_ms());
                    std::lock_guard<std::mutex> lock(m);
                    return fired.size() >= 2 && client->state().replies >= 1;
                }, 5000),
                "assignment listener fired for pool");
    {
        std::lock_guard<std::mutex> lock(m);
        TEST_ASSERT(fired.size() == 2, "one fire per space");
        TEST_ASSERT(fired[0].space_id == 7 && fired[1].space_id == 8,
                    "pool spaces in push order");
        TEST_ASSERT(fired[0].version == 1 && fired[1].version == 1, "versions");
        TEST_ASSERT(fired[0].assigned_cell_id == 31, "assigned cell recorded");
        TEST_ASSERT(fired[0].ready, "ready recorded");
    }
    TEST_ASSERT(client->space_assign_count() == 2, "client assignment face");

    // Heartbeat re-push (version does not advance) -> the listener does not fire again (dedup face)
    const auto keep_deadline = std::chrono::steady_clock::now() + 200ms;
    while (std::chrono::steady_clock::now() < keep_deadline) {
        client->pump(now_ms());
        std::this_thread::sleep_for(10ms);
    }
    {
        std::lock_guard<std::mutex> lock(m);
        TEST_ASSERT(fired.size() == 2, "no duplicate fires on heartbeat re-push");
        TEST_ASSERT(client->state().replies >= 3, "heartbeats flowed");
    }

    client->stop();
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- link-loss grace freeze + review-based re-admission (L101 link-loss policy slice) ----------
// Cell-side control-plane link loss: the link stays down past the grace window (link_grace_ms) -> the freeze listener fires
// once (host stops simulation + closes the gate); after reconnection it unfreezes only when World re-admits (961 accepted)
// -- link recovery alone does not unfreeze (§4: cannot unfreeze by itself; review follows the 961 verdict).
// World restarts on a fixed port (a new World at the same address); unchanged client endpoint configuration suffices to redial.

bool test_grace_freeze_and_readmit() {
    std::cout << "Running: test_grace_freeze_and_readmit..." << std::endl;
    WorldEnd server;
    server.fixed_m1_port = 18877;
    TEST_ASSERT(server.start(116), "world started on fixed port");

    world_app::CellRegisterConfig cfg;
    cfg.world_host = "127.0.0.1";
    cfg.world_port = 18877;
    cfg.cell_id = 61;
    cfg.advertise_host = "127.0.0.1";
    cfg.advertise_port = 8805;
    cfg.start_epoch = 9;
    cfg.route_json = kRouteJson;
    cfg.heartbeat_ms = 40;
    cfg.link_grace_ms = 150;  // test window (production default 15000)
    std::atomic<int> freeze_fires = 0;
    std::atomic<int> grace_fires = 0;
    std::atomic<int> readmit_fires = 0;
    auto client = world_app::makeCellRegisterClient(cfg);
    client->set_link_freeze_listener([&](world_app::LinkFreezeReason reason) {
        ++freeze_fires;
        if (reason == world_app::LinkFreezeReason::kGraceExpired) {
            ++grace_fires;
        }
    });
    client->set_readmit_listener([&] { ++readmit_fires; });
    TEST_ASSERT(client->start(), "client started");
    TEST_ASSERT(wait_until([&] {
                    client->pump(now_ms());
                    return client->state().replies >= 1;
                }, 5000),
                "first registration");
    TEST_ASSERT(client->state().accepted, "accepted before outage");
    TEST_ASSERT(freeze_fires == 0 && readmit_fires == 0, "no freeze while link up");

    // Control-plane link loss: World fully stopped -> link down -> freeze at grace expiry (fires once)
    server.stop();
    TEST_ASSERT(wait_until([&] {
                    client->pump(now_ms());
                    return freeze_fires.load() >= 1;
                }, 5000),
                "freeze fired after grace expiry");
    TEST_ASSERT(grace_fires == 1, "reason = grace expired");
    TEST_ASSERT(client->state().frozen, "frozen state visible");
    const auto frozen_at = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - frozen_at < std::chrono::milliseconds(250)) {
        client->pump(now_ms());
        std::this_thread::sleep_for(10ms);
    }
    TEST_ASSERT(freeze_fires == 1, "freeze fires once per outage");

    // A new World at the same address -> client redials -> new World re-admits (961 code 1) -> unfreeze
    WorldEnd world2;
    world2.fixed_m1_port = 18877;
    TEST_ASSERT(world2.start(116), "world restarted on same port");
    TEST_ASSERT(wait_until([&] {
                    client->pump(now_ms());
                    return readmit_fires.load() >= 1;
                }, 5000),
                "re-admitted after fresh acceptance");
    TEST_ASSERT(freeze_fires == 1 && grace_fires == 1, "no re-freeze on recovery");
    TEST_ASSERT(!client->state().frozen, "frozen cleared on re-admission");
    TEST_ASSERT(client->state().accepted, "re-admission accepted");
    // The redial's first admission is code 1, then the 40ms heartbeat's idempotent refresh is code 2 -- the read face takes the latest receipt,
    // so assert the admission code family (1/2 both = World has re-recognized this peer)
    const auto re_code = client->state().code;
    TEST_ASSERT(re_code == world_app::kCellRegisterAccepted
                    || re_code == world_app::kCellRegisterAcceptedIdempotent,
                "re-admission adjudicated accepted (fresh or idempotent)");

    client->stop();
    world2.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- D24 timeline quantified: disconnected lease window -> grace freeze -> no advance / no downstream -> review-based recovery ----------
// Baseline (a development verification window, not a production promise): heartbeat 5s / cell grace 15s / World expiry 30s
// (06 §6; the config.hpp default comments use the same terms). This example scales the windows down (grace 200ms). Four moments are pinned:
// (1) A disconnect does not stop service immediately -- the grace window is a lease: intents are still admitted and executed, downstream emissions continue;
// (2) freeze at grace expiry -- fired through the production wiring (freeze listener -> set_frozen): the admission
// gate closes (new input rejected) and downstream emission stops (external side effects halt at the freeze moment);
// (3) recovery follows only a 961 review-based admission -- World restarts at the same address -> first admission -> unfreeze -> gate reopens ->
//     downstream resumes (re-queuing of accepted-but-stranded intents after recovery is pinned by the single-face example test_cell_kernel_freeze_face;
//     not repeated here).
// World-side "release only on expiry (the late-release half)" and revival reconciliation are pinned by test_revived_cell_reclaims_
// and_reconciles; the safe ordering of the two windows (cell self-freezes first, World removes later) is pinned here by the default-window
// config assertions.

world_app::IntentEnvelope make_timeline_create_intent(std::uint64_t entity_id,
                                                     std::uint64_t session_id,
                                                     std::uint64_t request_id = 0) {
    protocol::CellCreateEntity msg;
    msg.entityId = entity_id;
    msg.entityType = protocol::EntityType::PLAYER;
    msg.spaceId = 1;
    msg.position.x = 1.0f;
    msg.position.y = 2.0f;
    msg.position.z = 3.0f;
    world_app::IntentEnvelope intent;
    intent.type = protocol::MessageType::CELL_CREATE_ENTITY;
    intent.frame = protocol::MessageCodec::encode(msg, session_id);
    intent.session_id = session_id;
    intent.request_id = request_id;
    return intent;
}

world_app::IntentEnvelope make_timeline_move_intent(std::uint64_t entity_id,
                                                    std::uint64_t session_id) {
    protocol::CellEntityMove msg;
    msg.entityId = entity_id;
    msg.newPos.x = 4.0f;
    msg.newPos.y = 5.0f;
    msg.newPos.z = 6.0f;
    world_app::IntentEnvelope intent;
    intent.type = protocol::MessageType::CELL_ENTITY_MOVE;
    intent.frame = protocol::MessageCodec::encode(msg, session_id);
    intent.session_id = session_id;
    return intent;
}

bool test_cell_freeze_timeline_lease_and_recovery() {
    std::cout << "Running: test_cell_freeze_timeline_lease_and_recovery..."
              << std::endl;
    // Safety ordering (D24 baseline, default-window config assertions): cell grace < World expiry -- the cell
    // self-freezes first (no advance, no side effects), and World removes and releases later.
    TEST_ASSERT(world_app::WorldAppConfig{}.linkGraceMs
                    < world_app::WorldAppConfig{}.cellExpiryMs,
                "safety ordering: cell grace shorter than world expiry");

    WorldEnd server;
    server.fixed_m1_port = 18899;
    TEST_ASSERT(server.start(131), "world started on fixed port");

    cell_test::CellHost host;
    host.config.tickRateMs = 10;
    host.config.linkGraceMs = 200;  // test window (production default 15000)
    host.config.m1RouteJson = kRouteJson;
    TEST_ASSERT(host.start(server.world->m1Link().listenPort(), 21),
                "cell host started and dialed world");
    TEST_ASSERT(wait_until([&] {
                    return host.register_client->state().accepted;
                }, 5000),
                "first registration accepted");

    // (1) Link present: the full chain of admission + execution + downstream is live
    TEST_ASSERT(host.cell->submitIntent(
                    make_timeline_create_intent(42, 3001, 7001)),
                "create accepted while link up");
    TEST_ASSERT(wait_until([&] {
                    return host.cell->resolveIntentPlayer(3001) == 42;
                }, 3000),
                "create executed at tick boundary");
    TEST_ASSERT(host.cell->submitIntent(make_timeline_move_intent(42, 3001)),
                "move accepted while link up");
    TEST_ASSERT(wait_until([&] {
                    return host.egress.deliver_count.load() >= 1;
                }, 3000),
                "downstream emitted while link up");

    // (2) Disconnected lease window: World fully stopped, grace not yet expired -- admissions and execution continue (a brief disconnect does not stop service)
    server.stop();
    TEST_ASSERT(host.cell->submitIntent(make_timeline_move_intent(42, 3001)),
                "lease window: intent still accepted during grace");
    TEST_ASSERT(wait_until([&] {
                    return host.egress.deliver_count.load() >= 2;
                }, 3000),
                "lease window: downstream still emitted during grace");
    TEST_ASSERT(!host.cell->frozen(), "no freeze within grace window");

    // (3) Freeze at grace expiry (fired through the production wiring): admission gate closed + downstream emission stopped
    TEST_ASSERT(wait_until([&] { return host.cell->frozen(); }, 3000),
                "freeze fired at grace expiry via production wiring");
    TEST_ASSERT(host.freeze_count.load() == 1, "freeze fired exactly once");
    TEST_ASSERT(
        !host.cell->submitIntent(make_timeline_create_intent(43, 3002, 7002)),
        "admission gate closed when frozen");
    const auto downstream_at_freeze = host.egress.deliver_count.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    TEST_ASSERT(host.egress.deliver_count.load() == downstream_at_freeze,
                "downstream stopped while frozen (side effects halted)");
    TEST_ASSERT(host.cell->resolveIntentPlayer(3001) == 42,
                "session binding survives freeze");

    // (4) Recovery follows only a 961 review-based admission: restart at the same address -> first admission -> unfreeze -> gate reopens -> downstream resumes
    WorldEnd world2;
    world2.fixed_m1_port = 18899;
    TEST_ASSERT(world2.start(131), "world restarted on same address");
    TEST_ASSERT(wait_until([&] { return host.readmit_count.load() >= 1; }, 5000),
                "re-admitted via fresh acceptance after restart");
    TEST_ASSERT(!host.cell->frozen(), "gate reopened on re-admission");
    TEST_ASSERT(host.cell->submitIntent(make_timeline_move_intent(42, 3001)),
                "admission gate reopened after re-admission");
    TEST_ASSERT(wait_until([&] {
                    return host.egress.deliver_count.load() > downstream_at_freeze;
                }, 3000),
                "downstream resumed after re-admission");

    host.stop();
    world2.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- incompatible-contract self-freeze: 961 code 5 triggers the freeze listener (same contract as code 3) ----------

bool test_production_client_incompat_freeze() {
    std::cout << "Running: test_production_client_incompat_freeze..." << std::endl;
    WorldEnd server;
    TEST_ASSERT(server.start(130), "world started with M1 port");

    world_app::CellRegisterConfig cfg;
    cfg.world_host = "127.0.0.1";
    cfg.world_port = server.world->m1Link().listenPort();
    cfg.cell_id = 71;
    cfg.advertise_host = "127.0.0.1";
    cfg.advertise_port = 8806;
    cfg.start_epoch = 11;
    cfg.route_json = kRouteJson;
    cfg.heartbeat_ms = 40;
    // Fault injection (declared_compat e2e injection, same convention as authority_epoch): the declared projection
    // differs from this process's -> World judges code 5. 0 = default to this process's projection (the correct face).
    cfg.declared_compat = world_app::contract_compat_projection() + 1;

    std::atomic<int> freeze_fires = 0;
    std::atomic<int> adjud_rejects = 0;
    auto client = world_app::makeCellRegisterClient(cfg);
    client->set_link_freeze_listener([&](world_app::LinkFreezeReason reason) {
        ++freeze_fires;
        if (reason == world_app::LinkFreezeReason::kAdjudicationRejected) {
            ++adjud_rejects;
        }
    });
    TEST_ASSERT(client->start(), "client started");
    TEST_ASSERT(wait_until([&] {
                    client->pump(now_ms());
                    return client->state().replies >= 1;
                }, 5000),
                "first incompatible registration reply");
    const auto st = client->state();
    TEST_ASSERT(st.replied && !st.accepted, "incompatible not accepted");
    TEST_ASSERT(st.code == world_app::kCellRegisterRejectedIncompatible, "code 5");
    TEST_ASSERT(server.world->registered_cell_count() == 0, "world admitted nothing");

    // Heartbeat resends (heartbeat_ms=40) keep receiving code 5 -- the freeze fires only once (guard)
    TEST_ASSERT(wait_until([&] {
                    client->pump(now_ms());
                    return freeze_fires.load() >= 1;
                }, 5000),
                "freeze fired on adjudication rejection");
    TEST_ASSERT(adjud_rejects == 1, "reason = adjudication rejected");
    TEST_ASSERT(client->state().frozen, "frozen state visible");
    TEST_ASSERT(freeze_fires == 1, "freeze fires once across repeated code 5");

    // A client with the same ID and a correct projection -> first registration admitted (the old wrong projection was never registered, no epoch conflict)
    client->stop();
    cfg.declared_compat = 0;
    auto client2 = world_app::makeCellRegisterClient(cfg);
    TEST_ASSERT(client2->start(), "correct client started");
    TEST_ASSERT(wait_until([&] {
                    client2->pump(now_ms());
                    return client2->state().replies >= 1;
                }, 5000),
                "correct compat registration");
    TEST_ASSERT(client2->state().accepted, "correct compat accepted");
    TEST_ASSERT(server.world->registered_cell_count() == 1, "world admitted one");

    client2->stop();
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- stale-executor isolation: epoch watermark (L101 isolation slice) ----------
// Expiry removal forgets the registration, but the highest epoch this process ever admitted is kept (in-memory watermark): after removal an old
// epoch (< watermark) resurrection is rejected (code 3, registration is not revived) -- a stale executor cannot exploit removal to impersonate a
// first registration; the same epoch (= watermark, the same incarnation redialing after a disconnect) is still admitted as a first registration (semantics of batch 24 kept).
// Persistent tombstones (across World restarts) follow the management journal batch.

bool test_stale_epoch_watermark_isolation() {
    std::cout << "Running: test_stale_epoch_watermark_isolation..." << std::endl;
    WorldEnd server;
    server.config.cellExpiryMs = 150;  // test window (production default 30000)
    TEST_ASSERT(server.start(117), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;

    CellEnd old_end;
    TEST_ASSERT(dial_cell(server, old_end, "cell-old"), "old epoch end dialed");
    CellEnd new_end;
    TEST_ASSERT(dial_cell(server, new_end, "cell-new"), "new epoch end dialed");
    RegisterReply r;
    TEST_ASSERT(
        register_roundtrip(old_end, 7101, 51, 100, "127.0.0.1", 9205, 0, 0, 0, true, r),
        "old epoch first registration");
    TEST_ASSERT(r.code == world_app::kCellRegisterAccepted, "code accepted");
    TEST_ASSERT(
        register_roundtrip(new_end, 7102, 51, 200, "127.0.0.1", 9206, 0, 0, 0, true, r),
        "new epoch replaced");
    TEST_ASSERT(r.code == world_app::kCellRegisterAccepted, "replace accepted");
    const auto* reg = server.world->find_cell_registration(51);
    TEST_ASSERT(reg != nullptr && reg->start_epoch == 200, "registry holds new epoch");

    // Both ends go silent -> expiry removal (registration forgotten, watermark kept)
    TEST_ASSERT(wait_until([&] { return server.world->registered_cell_count() == 0; },
                           3000),
                "entry expired and removed");

    // Stale-epoch resurrection: watermark 200 rejects 100 -> code 3, registration not revived
    TEST_ASSERT(
        register_roundtrip(old_end, 7103, 51, 100, "127.0.0.1", 9205, 0, 0, 0, true, r),
        "stale resurrection roundtrip");
    TEST_ASSERT(!r.accepted, "stale resurrection rejected");
    TEST_ASSERT(r.code == world_app::kCellRegisterRejectedStaleEpoch, "code stale epoch");
    TEST_ASSERT(server.world->registered_cell_count() == 0, "no resurrection entry");

    // Same-epoch (= watermark) resurrection: the same incarnation redials -> admitted as a first registration (batch 24 semantics kept)
    TEST_ASSERT(
        register_roundtrip(new_end, 7104, 51, 200, "127.0.0.1", 9206, 0, 0, 0, true, r),
        "same epoch resurrection roundtrip");
    TEST_ASSERT(r.accepted, "same epoch admitted fresh");
    TEST_ASSERT(r.code == world_app::kCellRegisterAccepted, "code fresh accepted");
    reg = server.world->find_cell_registration(51);
    TEST_ASSERT(reg != nullptr && reg->start_epoch == 200, "re-entry holds same epoch");

    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- Space reclamation and re-assignment (L108 first reclamation slice) ----------
// 962 = per-Space authoritative ownership view (monotonic version): expiry releases owner->0 (version unchanged --
// no claim happened, so no advance), then re-claim advances the version by +1 (continuous -- guards against offline former-owner ABA replay); the former owner re-
// registers (same-epoch watermark permits it) and immediately receives the full-pool view (including the ready=0 revocation marker for the Space it lost)
// -- gaps during the offline period converge on re-registration; there is no eternal stale routing.

bool test_space_release_and_reclaim() {
    std::cout << "Running: test_space_release_and_reclaim..." << std::endl;
    WorldEnd server;
    server.config.assignSpaces = {{7, 0}, {8, 0}};
    server.config.cellExpiryMs = 150;  // test window (production default 30000)
    TEST_ASSERT(server.start(118), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    std::map<std::uint64_t, SpaceAssignFrame> assigns;
    g_assigns = &assigns;

    // Starting topology version (L120 topology-producer wiring): no change at first boot = 0 undeclared
    TEST_ASSERT(server.world->topology_version() == 0,
                "topology starts undeclared (0)");

    // A (cell 31) claims 7/8 v1
    CellEnd cell_a;
    TEST_ASSERT(dial_cell(server, cell_a, "cell-a"), "cell a dialed");
    RegisterReply r;
    TEST_ASSERT(
        register_roundtrip(cell_a, 9801, 31, 1, "127.0.0.1", 9207, 0, 0, 0, true, r),
        "cell a registered");
    TEST_ASSERT(wait_until([&] {
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    const auto it = assigns.find(7);
                    return it != assigns.end() && it->second.ready;
                }, 3000),
                "cell a claimed space 7");
    // Two committed topology changes (one claim each for 7/8) -> global topology version 2
    TEST_ASSERT(server.world->topology_version() == 2,
                "two claims advance topology to 2");

    // A goes silent (link maintained) -> expiry release: owner->0, version unchanged (no claim means no advance)
    TEST_ASSERT(wait_until([&] {
                    const auto* a7 = server.world->find_space_assignment(7);
                    return a7 != nullptr && a7->cell_id == 0;
                }, 3000),
                "expired cell releases ownership");
    const auto* a7 = server.world->find_space_assignment(7);
    TEST_ASSERT(a7 != nullptr && a7->version == 1, "release keeps version");
    TEST_ASSERT(server.world->registered_cell_count() == 0, "registry emptied");
    // Releases are committed topology changes too (one each for 7/8) -> topology version 2 -> 4
    TEST_ASSERT(server.world->topology_version() == 4,
                "releases advance topology to 4");

    // B (cell 32) registers and claims -> v2 (continuous version, guards against offline former-owner ABA)
    CellEnd cell_b;
    TEST_ASSERT(dial_cell(server, cell_b, "cell-b"), "cell b dialed");
    TEST_ASSERT(
        register_roundtrip(cell_b, 9802, 32, 1, "127.0.0.1", 9208, 0, 0, 0, true, r),
        "cell b registered");
    TEST_ASSERT(wait_until([&] {
                    const auto* a7b = server.world->find_space_assignment(7);
                    return a7b != nullptr && a7b->cell_id == 32 && a7b->version == 2;
                }, 3000),
                "cell b reclaims at version 2");
    // One re-claim each for 7/8 -> topology version 4 -> 6 (a separate domain from per-Space versions:
    // assignment version 7->2 and 8->2, while the global topology version advances continuously)
    TEST_ASSERT(server.world->topology_version() == 6,
                "two reclaims advance topology to 6");
    TEST_ASSERT(wait_until([&] {
                    cell_b.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    const auto it = assigns.find(7);
                    return it != assigns.end() && it->second.ready
                           && it->second.assigned_cell_id == 32
                           && it->second.version == 2;
                }, 3000),
                "cell b receives ownership push at v2");

    // A re-registers (same epoch, watermark permits it, takes the first-registration path) -> receives revocation markers for 7/8 at v2 (owner B)
    TEST_ASSERT(
        register_roundtrip(cell_a, 9803, 31, 1, "127.0.0.1", 9207, 0, 0, 0, true, r),
        "cell a re-admitted fresh");
    TEST_ASSERT(r.code == world_app::kCellRegisterAccepted, "fresh admission");
    TEST_ASSERT(wait_until([&] {
                    cell_a.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    const auto it = assigns.find(7);
                    return it != assigns.end() && !it->second.ready
                           && it->second.assigned_cell_id == 32
                           && it->second.version == 2;
                }, 3000),
                "old owner converges to revocation view");

    g_assigns = nullptr;
    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- old-end revival (D24 scenario 5 mechanical face): sweep -> same-epoch re-registration -> re-claim -> 967 reconciliation ----------
// Revival admission already has slices (heartbeat example: same-epoch re-registration after expiry = first registration; release example: another cell claims +
// the former owner converges on the revocation marker); here the full chain of a same-epoch old end reviving itself is pinned: during the link-loss window no one
// automatically takes over the pool slot (owner=0, Space stays in the pool), revival re-claims with an advancing version (guards against offline former-owner ABA), and 967 reconciliation
// has two faces -- self-reporting the new re-claimed version = match recovery; self-reporting the pre-sweep old view = version conflict and freeze
// (the old view does not pass the gate silently; the safe side).
bool test_revived_cell_reclaims_and_reconciles() {
    std::cout << "Running: test_revived_cell_reclaims_and_reconciles..." << std::endl;
    WorldEnd server;
    server.config.assignSpaces = {{503, 0}, {504, 0}};
    server.config.cellExpiryMs = 150;  // test window (production default 30000)
    TEST_ASSERT(server.start(119), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    std::map<std::uint64_t, SpaceAssignFrame> assigns;
    g_assigns = &assigns;

    // First registration claims 503/504 v1 (link maintained, silence to await expiry)
    CellEnd cell;
    TEST_ASSERT(dial_cell(server, cell, "cell-revive"), "cell dialed");
    RegisterReply r;
    TEST_ASSERT(
        register_roundtrip(cell, 9901, 21, 9, "127.0.0.1", 9209, 0, 0, 0, true, r),
        "cell registered epoch 9");
    TEST_ASSERT(wait_until([&] {
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    return assigns.count(503) && assigns.count(504)
                           && assigns[503].ready && assigns[504].ready
                           && assigns[503].version == 1
                           && assigns[503].assigned_cell_id == 21;
                }, 3000),
                "both pool spaces claimed at v1");

    // Expiry sweep: registration removed, 503/504 owner->0 with versions unchanged; no automatic takeover during the link-loss window
    TEST_ASSERT(wait_until([&] {
                    const auto* a = server.world->find_space_assignment(503);
                    const auto* b = server.world->find_space_assignment(504);
                    return a != nullptr && b != nullptr && a->cell_id == 0
                           && b->cell_id == 0;
                }, 3000),
                "expiry releases both spaces to pool");
    TEST_ASSERT(server.world->registered_cell_count() == 0, "registry emptied");
    {
        const auto* a = server.world->find_space_assignment(503);
        TEST_ASSERT(a != nullptr && a->version == 1, "release keeps version");
    }

    // Revival: same cell and same epoch re-registers -> admitted as a first registration (the watermark does not block a same epoch)
    TEST_ASSERT(
        register_roundtrip(cell, 9902, 21, 9, "127.0.0.1", 9209, 0, 0, 0, true, r),
        "revived cell re-admitted");
    TEST_ASSERT(r.code == world_app::kCellRegisterAccepted, "fresh admission code 1");

    // Re-claim: version advances to v2 (guards ABA) + the ready=1 ownership view is pushed to the revived end
    TEST_ASSERT(wait_until([&] {
                    const auto* a = server.world->find_space_assignment(503);
                    const auto* b = server.world->find_space_assignment(504);
                    return a != nullptr && b != nullptr && a->cell_id == 21
                           && b->cell_id == 21 && a->version == 2 && b->version == 2;
                }, 3000),
                "revived cell reclaims both at v2");
    TEST_ASSERT(wait_until([&] {
                    cell.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    return assigns.count(503) && assigns.count(504)
                           && assigns[503].ready && assigns[504].ready
                           && assigns[503].assigned_cell_id == 21
                           && assigns[504].assigned_cell_id == 21
                           && assigns[503].version == 2 && assigns[504].version == 2;
                }, 3000),
                "revived cell receives ownership pushes at v2");

    // 967 reconciliation recovery face: 503 self-reports the new re-claimed version v2 -> admitted and booked, no conflict
    TEST_ASSERT(cell.send_space_report(9903, 21, 9, 503, 2, 77),
                "reconcile report at reclaimed v2");
    TEST_ASSERT(wait_until([&] {
                    cell.pump();
                    return server.world->space_report_count() >= 1;
                }, 3000),
                "matched report processed");
    TEST_ASSERT(server.world->conflicted_space_count() == 0,
                "v2 self-report matches authority");

    // 967 reconciliation isolation face: 504 self-reports the pre-sweep old view v1 -> version conflict and freeze (owner preserved)
    TEST_ASSERT(cell.send_space_report(9904, 21, 9, 504, 1, 77),
                "stale pre-sweep view self-reported");
    TEST_ASSERT(wait_until([&] {
                    cell.pump();
                    return server.world->space_report_count() >= 2
                           && server.world->conflicted_space_count() == 1;
                }, 3000),
                "stale version self-report freezes space 504");
    {
        const auto* b = server.world->find_space_assignment(504);
        TEST_ASSERT(b != nullptr && b->cell_id == 21, "frozen space keeps owner");
    }

    g_assigns = nullptr;
    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- persistent tombstone (L101 management journal slice): epoch watermark survives a World restart ----------
// Batch 27's watermark is an in-memory face (forgotten on restart) -- the tombstone journal writes "the highest start epoch this process has ever admitted"
// to disk, so stale-executor isolation survives a World restart. Same-epoch redials are still admitted (batch 24 semantics are preserved across
// restarts); without a tombstone the watermark stays in memory only (does not pretend to remember anything from before the restart).
bool test_watermark_journal_persists_across_restart() {
    std::cout << "Running: test_watermark_journal_persists_across_restart..." << std::endl;
    namespace fs = std::filesystem;
    const fs::path journal_dir = fs::temp_directory_path()
        / ("apollo-restart-e2e-" + std::to_string(::getpid()));
    fs::create_directories(journal_dir);  // The temporary directory does not create a pit ledger automatically: create it explicitly before writing to disk
    const fs::path journal = journal_dir / "tombstone-wm.txt";
    fs::remove(journal);

    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;

    // W1: admits cell 21 epoch 5 (first registration) -> stops. Watermark 5 goes into the tombstone.
    WorldEnd w1;
    w1.config.worldJournalPath = journal.string();
    TEST_ASSERT(w1.start(121), "w1 started with journal");
    CellEnd c1;
    TEST_ASSERT(dial_cell(w1, c1, "cell-w1"), "cell dialed w1");
    RegisterReply r;
    TEST_ASSERT(register_roundtrip(c1, 4101, 21, 5, "127.0.0.1", 9301, 1, 10, 0, true, r),
                "w1 fresh admission epoch 5");
    TEST_ASSERT(r.code == world_app::kCellRegisterAccepted, "accepted code 1");
    w1.stop();

    // W2: restarts with the same tombstone -- epoch 4 resurrection is rejected code 3 (the watermark comes from the journal, memory is empty);
    // epoch 5 is still admitted as a first registration for the same epoch; epoch 6 is admitted as a replacement and the watermark advances to 6 on disk.
    WorldEnd w2;
    w2.config.worldJournalPath = journal.string();
    TEST_ASSERT(w2.start(122), "w2 restarted with journal");
    CellEnd c2;
    TEST_ASSERT(dial_cell(w2, c2, "cell-w2"), "cell dialed w2");
    TEST_ASSERT(register_roundtrip(c2, 4102, 21, 4, "127.0.0.1", 9301, 1, 10, 0, true, r),
                "stale epoch 4 roundtrip");
    TEST_ASSERT(r.code == world_app::kCellRegisterRejectedStaleEpoch,
                "journal watermark rejects 4");
    TEST_ASSERT(register_roundtrip(c2, 4103, 21, 5, "127.0.0.1", 9301, 1, 10, 0, true, r),
                "same-epoch 5 roundtrip");
    TEST_ASSERT(r.code == world_app::kCellRegisterAccepted,
                "same epoch 5 admitted fresh across restart");
    TEST_ASSERT(register_roundtrip(c2, 4104, 21, 6, "127.0.0.1", 9301, 1, 10, 0, true, r),
                "new epoch 6 roundtrip");
    TEST_ASSERT(r.code == world_app::kCellRegisterAccepted, "epoch 6 replaced");
    w2.stop();

    // W3: epoch 5 is rejected again on resurrection (journal watermark 6); epoch 6 is admitted for the same epoch.
    WorldEnd w3;
    w3.config.worldJournalPath = journal.string();
    TEST_ASSERT(w3.start(123), "w3 restarted with journal");
    CellEnd c3;
    TEST_ASSERT(dial_cell(w3, c3, "cell-w3"), "cell dialed w3");
    TEST_ASSERT(register_roundtrip(c3, 4105, 21, 5, "127.0.0.1", 9301, 1, 10, 0, true, r),
                "stale epoch 5 roundtrip");
    TEST_ASSERT(r.code == world_app::kCellRegisterRejectedStaleEpoch,
                "journal watermark rejects 5");
    TEST_ASSERT(register_roundtrip(c3, 4106, 21, 6, "127.0.0.1", 9301, 1, 10, 0, true, r),
                "same-epoch 6 roundtrip");
    TEST_ASSERT(r.code == world_app::kCellRegisterAccepted, "same epoch 6 admitted");
    w3.stop();

    // Control group: no tombstone = in-memory watermark only -- forgotten on restart, epoch 7 is still admitted.
    WorldEnd w4;
    TEST_ASSERT(w4.start(124), "w4 started without journal");
    CellEnd c4;
    TEST_ASSERT(dial_cell(w4, c4, "cell-w4"), "cell dialed w4");
    TEST_ASSERT(register_roundtrip(c4, 4107, 23, 8, "127.0.0.1", 9304, 1, 10, 0, true, r),
                "w4 fresh admission epoch 8");
    TEST_ASSERT(r.code == world_app::kCellRegisterAccepted, "accepted");
    w4.stop();
    WorldEnd w5;
    TEST_ASSERT(w5.start(125), "w5 restarted without journal");
    CellEnd c5;
    TEST_ASSERT(dial_cell(w5, c5, "cell-w5"), "cell dialed w5");
    TEST_ASSERT(register_roundtrip(c5, 4108, 23, 7, "127.0.0.1", 9304, 1, 10, 0, true, r),
                "epoch 7 roundtrip without journal");
    TEST_ASSERT(r.code == world_app::kCellRegisterAccepted,
                "no journal: watermark forgotten on restart");
    g_replies = nullptr;
    w5.stop();

    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- management journal v2 (disconnect-reconciliation batch A slice): assignment terminal state survives a restart ----------
// A/R/B rows (design draft world-reconciliation §2): an ownership transfer is recorded as A (write-ahead --
// 962 is pushed only after the A row is appended and flushed, so the durable decision precedes the external declaration), a release as R (owner
// zeroed, version unchanged), and a boot as B (restart epoch = max B + 1, record before opening the admission face). On load,
// terminal-state reconstruction = the last A/R row per Space is the ownership; v1 bare rows are still parsed as T (no migration).
// After a restart, a Space is not rebuilt onto another end before its former owner returns (design draft §4 row "no-show in the expiry window") -- on load the
// former owner enters a pending expiry window (cellExpiryMs); if it does not return in that window the Space is released to the pool (R row), and re-claiming
// advances the version by +1 based on the loaded version (pool-entry reconstruction keeps the historical version to prevent ABA regression).
bool test_journal_v2_assignment_state_across_restart() {
    std::cout << "Running: test_journal_v2_assignment_state_across_restart..." << std::endl;
    namespace fs = std::filesystem;
    const fs::path journal_dir = "/tmp/apollo-cell-register-tests";
    fs::create_directories(journal_dir);  // The temporary directory does not create a pit ledger automatically: create it explicitly before writing to disk
    const fs::path journal = journal_dir / "journal-v2.txt";
    fs::remove(journal);

    // v1 compatibility seed: a bare row `81|9` = old-format watermark; after load, epoch 8's resurrection is rejected code 3.
    {
        std::ofstream seed(journal, std::ios::binary);
        seed << "81|9\n";
    }

    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    std::map<std::uint64_t, SpaceAssignFrame> assigns;
    g_assigns = &assigns;
    RegisterReply r;

    // W1: claim 61/62 -> A rows on disk; the B row casts the initial epoch at first boot (configured 77).
    WorldEnd w1;
    w1.config.worldJournalPath = journal.string();
    w1.config.assignSpaces = {{61, 0}, {62, 0}};
    w1.config.cellExpiryMs = 5000;  // This section is not about expiry (it stops and is collected immediately)
    TEST_ASSERT(w1.start(121), "w1 started with journal");
    CellEnd cx;
    TEST_ASSERT(dial_cell(w1, cx, "cell-compat"), "compat cell dialed");
    TEST_ASSERT(register_roundtrip(cx, 4201, 81, 8, "127.0.0.1", 9350, 1, 10, 0, true, r),
                "compat stale epoch 8 roundtrip");
    TEST_ASSERT(r.code == world_app::kCellRegisterRejectedStaleEpoch,
                "v1 bare line seeds watermark");
    CellEnd c1;
    TEST_ASSERT(dial_cell(w1, c1, "cell-w1"), "cell 71 dialed w1");
    TEST_ASSERT(register_roundtrip(c1, 4202, 71, 1, "127.0.0.1", 9301, 1, 10, 0, true, r),
                "cell 71 fresh admission");
    TEST_ASSERT(wait_until([&] {
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    return assigns.count(61) && assigns.count(62)
                           && assigns[61].ready && assigns[62].ready;
                }, 3000),
                "cell 71 claimed 61/62");
    // Write-ahead corroboration: a declaration has been sent = the A/B rows are already on disk.
    {
        std::ifstream in(journal, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        TEST_ASSERT(text.find("\nB 77\n") != std::string::npos,
                    "B row cast at first boot");
        TEST_ASSERT(text.find("\nA 61|71|1\n") != std::string::npos,
                    "A row 61 on disk");
        TEST_ASSERT(text.find("\nA 62|71|1\n") != std::string::npos,
                    "A row 62 on disk");
    }
    w1.stop();

    // W2 restart: loaded terminal state = 61/62 owned by 71 v1 (rebuilt before any registration); B casts epoch 78.
    WorldEnd w2;
    w2.config.worldJournalPath = journal.string();
    w2.config.assignSpaces = {{61, 0}, {62, 0}};
    w2.config.cellExpiryMs = 5000;  // Cell 71's return case is not disturbed by the pending expiry window
    TEST_ASSERT(w2.start(122), "w2 restarted with journal");
    const auto* s61 = w2.world->find_space_assignment(61);
    TEST_ASSERT(s61 != nullptr && s61->cell_id == 71 && s61->version == 1,
                "journal replays ownership before any registration");
    const auto* s62 = w2.world->find_space_assignment(62);
    TEST_ASSERT(s62 != nullptr && s62->cell_id == 71 && s62->version == 1,
                "journal replays space 62 ownership");

    // Corroborating ready registration of cell 72: does not steal 61/62 (no immediate rebuild onto another end), receives the owner 71
    // revocation marker; the 961 management epoch echoes the freshly cast 78 at restart.
    CellEnd c2;
    TEST_ASSERT(dial_cell(w2, c2, "cell-w2"), "cell 72 dialed w2");
    TEST_ASSERT(register_roundtrip(c2, 4203, 72, 1, "127.0.0.1", 9302, 1, 10, 0, true, r),
                "cell 72 registered");
    TEST_ASSERT(r.management_epoch == 78, "restart recasts management epoch max B + 1");
    TEST_ASSERT(wait_until([&] {
                    c2.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    return assigns.count(61) && !assigns[61].ready
                           && assigns[61].assigned_cell_id == 71;
                }, 3000),
                "absent owner keeps spaces; other cell gets revoke marker");
    const auto* after = w2.world->find_space_assignment(61);
    TEST_ASSERT(after != nullptr && after->cell_id == 71 && after->version == 1,
                "not rebuilt on other side");

    // Former owner 71 returns (admitted on same-epoch review) -> ownership stays and the version is unchanged (a refresh, not a transfer).
    CellEnd c1b;
    TEST_ASSERT(dial_cell(w2, c1b, "cell-w1b"), "cell 71 redialed w2");
    TEST_ASSERT(register_roundtrip(c1b, 4204, 71, 1, "127.0.0.1", 9301, 1, 10, 0, true, r),
                "cell 71 re-admitted after restart");
    TEST_ASSERT(r.code == world_app::kCellRegisterAccepted, "same epoch fresh admission");
    TEST_ASSERT(wait_until([&] {
                    c1b.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    return assigns[61].ready && assigns[61].assigned_cell_id == 71
                           && assigns[61].version == 1;
                }, 3000),
                "owner retains spaces at same version after restart");
    w2.stop();

    // W3: owner 71 does not return -> after one expiry window the pending ownership is released to the pool (R row on disk),
    // then cell 73's first registration reclaims it at v2 (the loaded version is kept -> re-claim +1 does not regress).
    WorldEnd w3;
    w3.config.worldJournalPath = journal.string();
    w3.config.assignSpaces = {{61, 0}, {62, 0}};
    w3.config.cellExpiryMs = 250;  // pending expiry window (test window)
    TEST_ASSERT(w3.start(123), "w3 restarted with journal");
    TEST_ASSERT(wait_until([&] {
                    const auto* p = w3.world->find_space_assignment(61);
                    return p != nullptr && p->cell_id == 0;
                }, 3000),
                "absent journal owner expires and releases");
    {
        std::ifstream in(journal, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        TEST_ASSERT(text.find("\nR 61\n") != std::string::npos,
                    "R row on disk for 61");
    }
    CellEnd c3;
    TEST_ASSERT(dial_cell(w3, c3, "cell-w3"), "cell 73 dialed w3");
    TEST_ASSERT(register_roundtrip(c3, 4205, 73, 1, "127.0.0.1", 9303, 1, 10, 0, true, r),
                "cell 73 registered on w3");
    TEST_ASSERT(wait_until([&] {
                    c3.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    return assigns.count(61) && assigns[61].ready
                           && assigns[61].assigned_cell_id == 73
                           && assigns[61].version == 2;
                }, 3000),
                "released space reclaimed at version 2");
    w3.stop();

    // Corrupt-row boot-refusal regression (v2 row format): an A row missing the version field = corrupt, boot explicitly refused.
    {
        std::ofstream out(journal, std::ios::app | std::ios::binary);
        out << "A 61|71\n";
    }
    WorldEnd w4;
    w4.config.worldJournalPath = journal.string();
    TEST_ASSERT(!w4.start(124), "corrupt v2 row refuses boot");

    g_assigns = nullptr;
    g_replies = nullptr;
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Monotonic basis for the restart pending-ownership window: when the journal carries no historical timestamp, the injected bootAtMs
// is the anchor, sharing the same steady-millisecond terms and cellExpiryMs as registered_at_ms.
bool test_journal_owner_boot_basis_window() {
    std::cout << "Running: test_journal_owner_boot_basis_window..." << std::endl;
    namespace fs = std::filesystem;
    const fs::path journal_dir = "/tmp/apollo-cell-register-tests";
    fs::create_directories(journal_dir);
    const fs::path journal = journal_dir / "boot-basis-window.txt";
    fs::remove_all(journal_dir);
    fs::create_directories(journal_dir);
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    std::map<std::uint64_t, SpaceAssignFrame> boot_assigns;
    g_assigns = &boot_assigns;

    // The source World first holds evidence of an existing management relationship (a T row), or boot freezes assignment for lack of a journal.
    {
        std::ofstream evidence(journal, std::ios::binary | std::ios::trunc);
        evidence << "80|8\n";
    }
    WorldEnd source;
    source.config.worldJournalPath = journal.string();
    source.config.assignSpaces = {{7, 0}, {8, 0}};
    TEST_ASSERT(source.start(140), "evidence source world started");
    CellEnd evidence_cell;
    RegisterReply r;
    TEST_ASSERT(dial_cell(source, evidence_cell, "cell-evidence"),
                "evidence cell dialed");
    TEST_ASSERT(register_roundtrip(evidence_cell, 4299, 81, 9, "127.0.0.1", 9400,
                                   1, 10, 0, true, r),
                "evidence cell registered");
    source.stop();

    // First boot generates the A terminal state; a v2 row holds only ownership/version, so the time basis must be supplied on restart.
    WorldEnd w1;
    w1.config.worldJournalPath = journal.string();
    w1.config.assignSpaces = {{7, 0}, {8, 0}};
    w1.config.cellExpiryMs = 0;
    TEST_ASSERT(w1.start(141), "journal source world started");
    CellEnd c1;
    TEST_ASSERT(dial_cell(w1, c1, "cell-w1"), "journal owner dialed");
    TEST_ASSERT(register_roundtrip(c1, 4301, 81, 9, "127.0.0.1", 9401, 1, 10, 0,
                                   true, r),
                "journal owner registered");
    TEST_ASSERT(wait_until([&] {
                    c1.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    return boot_assigns.count(7) > 0 && boot_assigns.count(8) > 0
                           && boot_assigns[7].ready && boot_assigns[8].ready
                           && boot_assigns[7].assigned_cell_id == 81
                           && boot_assigns[8].assigned_cell_id == 81;
                }, 3000),
                "journal source claimed both spaces");
    {
        std::lock_guard<std::mutex> lock(g_assigns_mutex);
        TEST_ASSERT(boot_assigns[7].assigned_cell_id == 81
                        && boot_assigns[7].version == 1,
                    "journal source assigned space 7");
        TEST_ASSERT(boot_assigns[8].assigned_cell_id == 81
                        && boot_assigns[8].version == 1,
                    "journal source assigned space 8");
    }
    w1.stop();
    g_assigns = nullptr;

    const auto write_journal = [&](std::uint64_t boot_basis_row) {
        std::ofstream out(journal, std::ios::binary | std::ios::trunc);
        out << "T 81|" << boot_basis_row << "\nB 77\n"
            << "A 7|81|1\nA 8|81|1\n";
    };

    // Historical anchor already past the window: does not rely on the current clock; on W2 boot the first tick releases it to the pool.
    const std::uint64_t expired_boot = world_app::steady_now_ms() - 100;
    write_journal(expired_boot);
    WorldEnd w2;
    w2.config.worldJournalPath = journal.string();
    w2.config.assignSpaces = {{7, 0}, {8, 0}};
    w2.config.bootAtMs = expired_boot;
    w2.config.cellExpiryMs = 40;
    TEST_ASSERT(w2.start(142), "expired injected basis booted");
    TEST_ASSERT(wait_until([&] {
                    const auto* first = w2.world->find_space_assignment(7);
                    const auto* second = w2.world->find_space_assignment(8);
                    return first != nullptr && first->cell_id == 0
                           && second != nullptr && second->cell_id == 0;
                }, 2000),
                "injected past boot basis releases both owners");
    w2.stop();

    // Historical anchor far from expiry: the real body's re-registration clears the pending state, reclaims by registration semantics with version +1.
    const std::uint64_t future_boot = world_app::steady_now_ms() + 1000000;
    write_journal(future_boot);
    WorldEnd w3;
    w3.config.worldJournalPath = journal.string();
    w3.config.assignSpaces = {{7, 0}, {8, 0}};
    w3.config.bootAtMs = future_boot;
    w3.config.cellExpiryMs = 2000;
    TEST_ASSERT(w3.start(143), "future injected basis booted");
    CellEnd c2;
    TEST_ASSERT(dial_cell(w3, c2, "cell-w3"), "journal owner redialed");
    TEST_ASSERT(register_roundtrip(c2, 4302, 81, future_boot + 1, "127.0.0.1", 9401, 1, 10, 0,
                                   true, r),
                "journal owner re-admitted");
    TEST_ASSERT(r.code == world_app::kCellRegisterAccepted,
                "restart owner re-admitted");
    {
        const auto* first = w3.world->find_space_assignment(7);
        const auto* second = w3.world->find_space_assignment(8);
        TEST_ASSERT(first != nullptr && first->cell_id == 81 && first->version == 2,
                    "injected future basis retains space 7");
        TEST_ASSERT(second != nullptr && second->cell_id == 81 && second->version == 2,
                    "injected future basis retains space 8");
    }
    g_replies = nullptr;
    g_assigns = nullptr;
    w3.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Write-ahead declaration gate (batch A): an A-row append failure = no external declaration -- the claim is rolled back in memory
// (the Space stays in the pool for retry on a later admission), no 962 is sent; the admission face runs as usual (R/B/T row failures follow
// batch 30's alert downgrade, availability first). A lock-write failure is a separate boot refusal; an A-row failure uses a post-boot volume unmount to
// reproduce it.
bool test_journal_v2_write_ahead_gates_declaration() {
    std::cout << "Running: test_journal_v2_write_ahead_gates_declaration..." << std::endl;
    namespace fs = std::filesystem;
    const fs::path missing_dir = "/tmp/apollo-cell-register-tests/missing-dir";
    fs::remove_all(missing_dir);
    {
        WorldEnd lock_probe;
        lock_probe.config.worldJournalPath = (missing_dir / "journal.txt").string();
        TEST_ASSERT(!lock_probe.start(136),
                    "world refuses boot when journal lock cannot be written");
    }
    fs::create_directories(missing_dir);
    WorldEnd server;
    server.config.worldJournalPath = (missing_dir / "journal.txt").string();
    server.config.assignSpaces = {{65, 0}, {66, 0}};
    TEST_ASSERT(server.start(126), "world started for write-ahead gate");
    fs::remove_all(missing_dir);  // Unmounting the volume after boot = a deterministic A-row append failure
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    std::map<std::uint64_t, SpaceAssignFrame> assigns;
    g_assigns = &assigns;
    CellEnd cell;
    TEST_ASSERT(dial_cell(server, cell, "cell-wa"), "cell dialed");
    RegisterReply r;
    TEST_ASSERT(register_roundtrip(cell, 4301, 74, 1, "127.0.0.1", 9306, 1, 10, 0, true, r),
                "registration accepted despite journal failure");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // Pump several ticks to confirm no late declaration
    TEST_ASSERT(server.world->assigned_space_count() == 0,
                "claim reverted when A row append failed");
    {
        std::lock_guard<std::mutex> lock(g_assigns_mutex);
        TEST_ASSERT(assigns.empty(), "no 962 ownership declaration sent");
    }
    g_assigns = nullptr;
    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- reconciliation self-reports and per-item adjudication (disconnect-reconciliation batch B slice) ----------
// 967 cell_space_report (design draft world-reconciliation §3/§4): after a 961 admission the cell
// self-reports its locally applied ownership view Space by Space (one frame per entry -- the generating chain has no duplicate groups); World
// checks each entry against the authoritative ownership table: a match is kept / a version conflict freezes that Space (no claim, no release, the conflict
// set observation face) / an unregistered authority (out-of-pool Space) freezes / a released-state report = convergence lag, not a conflict /
// reports from an unregistered or stale incarnation are discarded. There is no dedicated receipt -- the 962 full-pool authoritative view is the adjudication carrier.
bool test_cell_space_report_adjudication() {
    std::cout << "Running: test_cell_space_report_adjudication..." << std::endl;
    WorldEnd server;
    server.config.assignSpaces = {{71, 0}, {72, 0}};
    server.config.cellExpiryMs = 2500;  // test window (production default 30000)
    TEST_ASSERT(server.start(127), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    std::map<std::uint64_t, SpaceAssignFrame> assigns;
    g_assigns = &assigns;
    RegisterReply r;

    // cell 81 claims 71/72 v1.
    CellEnd cell_a;
    TEST_ASSERT(dial_cell(server, cell_a, "cell-report-a"), "cell a dialed");
    TEST_ASSERT(register_roundtrip(cell_a, 4401, 81, 1, "127.0.0.1", 9401, 1, 10, 0, true, r),
                "cell 81 registered");
    TEST_ASSERT(wait_until([&] {
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    return assigns.count(71) && assigns.count(72)
                           && assigns[71].ready && assigns[72].ready;
                }, 3000),
                "cell 81 claimed 71/72");

    // Matching self-reports: both Spaces are reported against the authoritative view -> no conflict, an idempotent repeat is not re-adjudicated.
    TEST_ASSERT(cell_a.send_space_report(1, 81, 1, 71, 1, 77), "report 71 v1");
    TEST_ASSERT(cell_a.send_space_report(2, 81, 1, 72, 1, 77), "report 72 v1");
    TEST_ASSERT(wait_until([&] {
                    cell_a.pump();  // dequeue and send (kAccepted = enqueued; only pumping puts it on the wire)
                    return server.world->space_report_count() >= 2;
                }, 3000),
                "match reports adjudicated");
    TEST_ASSERT(server.world->conflicted_space_count() == 0, "matching view: no conflict");
    TEST_ASSERT(cell_a.send_space_report(3, 81, 1, 71, 1, 77), "idempotent report");
    TEST_ASSERT(wait_until([&] {
                    cell_a.pump();
                    return server.world->space_report_count() >= 3;
                }, 3000),
                "idempotent report adjudicated");
    TEST_ASSERT(server.world->conflicted_space_count() == 0, "repeat keeps no conflict");

    // Conflicting self-report: 72 reports v9 (authority has v1) -> 72 is frozen; 71's report is unchanged and unaffected.
    TEST_ASSERT(cell_a.send_space_report(4, 81, 1, 72, 9, 77), "conflict report 72 v9");
    TEST_ASSERT(wait_until([&] {
                    cell_a.pump();
                    return server.world->conflicted_space_count() == 1;
                }, 3000),
                "version conflict freezes space 72");

    // Corroborating cell 82: 71/72 are both owned by 81 -- 71 receives a revocation marker, 72 is frozen and completely silent (no new assignment
    // and no revocation marker pushed). The ledger is cleared and rebooked: later assertions only look at frames received by cell 82
    // (the global ledger contains cell 81's existing frames and cannot serve as corroboration).
    CellEnd cell_b;
    {
        std::lock_guard<std::mutex> lock(g_assigns_mutex);
        assigns.clear();
    }
    TEST_ASSERT(dial_cell(server, cell_b, "cell-report-b"), "cell b dialed");
    TEST_ASSERT(register_roundtrip(cell_b, 4402, 82, 1, "127.0.0.1", 9402, 1, 10, 0, true, r),
                "cell 82 registered");
    TEST_ASSERT(wait_until([&] {
                    cell_b.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    return assigns.count(71) && !assigns[71].ready
                           && assigns[71].assigned_cell_id == 81;
                }, 3000),
                "cell 82 gets revoke marker for 71");
    {
        std::lock_guard<std::mutex> lock(g_assigns_mutex);
        TEST_ASSERT(!assigns.count(72), "frozen space 72 not pushed at all");
    }
    const auto* frozen = server.world->find_space_assignment(72);
    TEST_ASSERT(frozen != nullptr && frozen->cell_id == 81, "frozen space keeps owner");

    // Unregistered authority: reporting out-of-pool Space 999 -> +1 to the conflict set.
    TEST_ASSERT(cell_b.send_space_report(5, 82, 1, 999, 1, 77), "out-of-pool report");
    TEST_ASSERT(wait_until([&] {
                    cell_b.pump();
                    return server.world->conflicted_space_count() == 2;
                }, 3000),
                "unregistered authority freezes 999");

    // Expiry removal of cell 81: 71 is released to the pool normally (owner->0), the frozen 72 is not released.
    TEST_ASSERT(wait_until([&] {
                    const auto* a71 = server.world->find_space_assignment(71);
                    return a71 != nullptr && a71->cell_id == 0;
                }, 4000),
                "expired owner releases 71");
    const auto* held = server.world->find_space_assignment(72);
    TEST_ASSERT(held != nullptr && held->cell_id == 81, "conflict freeze blocks release");

    // A released-state report = convergence lag: cell 82 reports 71 (owner already 0) -> it does not enter the conflict set.
    TEST_ASSERT(cell_b.send_space_report(6, 82, 1, 71, 1, 77), "released-space report");
    TEST_ASSERT(wait_until([&] {
                    cell_b.pump();
                    return server.world->space_report_count() >= 5;
                }, 3000),
                "released-space report adjudicated");
    TEST_ASSERT(server.world->conflicted_space_count() == 2,
                "released-space report is convergence lag, not conflict");

    // Released 71 can be re-claimed (a freeze does not spill over): cell 83's first registration -> 71 v2, 72 stays frozen.
    CellEnd cell_c;
    TEST_ASSERT(dial_cell(server, cell_c, "cell-report-c"), "cell c dialed");
    TEST_ASSERT(register_roundtrip(cell_c, 4403, 83, 1, "127.0.0.1", 9403, 1, 10, 0, true, r),
                "cell 83 registered");
    TEST_ASSERT(wait_until([&] {
                    const auto* a71 = server.world->find_space_assignment(71);
                    return a71 != nullptr && a71->cell_id == 83 && a71->version == 2;
                }, 3000),
                "released 71 reclaimed at v2");
    const auto* still = server.world->find_space_assignment(72);
    TEST_ASSERT(still != nullptr && still->cell_id == 81 && server.world->conflicted_space_count() == 2,
                "72 stays frozen for claims and reports");

    // Reports from unregistered / stale incarnations: discarded without adjudication (the counter does not advance, the conflict set is unchanged; the pump runs the
    // full uplink/downlink send chain -- proving the discard happens at admission-face adjudication, not as a message stranded in a queue).
    TEST_ASSERT(cell_b.send_space_report(7, 77, 1, 71, 1, 77), "unregistered report");
    TEST_ASSERT(cell_b.send_space_report(8, 82, 9999, 71, 1, 77), "stale epoch report");
    {
        const auto deadline = std::chrono::steady_clock::now()
            + std::chrono::milliseconds(300);
        while (std::chrono::steady_clock::now() < deadline) {
            cell_b.pump();
            std::this_thread::sleep_for(10ms);
        }
    }
    TEST_ASSERT(server.world->space_report_count() == 6, "dropped reports not adjudicated");
    TEST_ASSERT(server.world->conflicted_space_count() == 2, "no conflict from dropped reports");

    g_assigns = nullptr;
    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Production-client self-report wiring (batch B): after a 961 admission CellRegisterClient automatically uploads 967 per Space
// (the applied ownership view) -- World's match adjudication finds no conflict.
bool test_production_client_space_report() {
    std::cout << "Running: test_production_client_space_report..." << std::endl;
    WorldEnd server;
    server.config.assignSpaces = {{7, 0}};
    TEST_ASSERT(server.start(128), "world started with M1 port");

    world_app::CellRegisterConfig cfg;
    cfg.world_host = "127.0.0.1";
    cfg.world_port = server.world->m1Link().listenPort();
    cfg.cell_id = 31;
    cfg.advertise_host = "127.0.0.1";
    cfg.advertise_port = 8803;
    cfg.start_epoch = 9;
    cfg.route_json = kRouteJson;
    cfg.heartbeat_ms = 40;
    auto client = world_app::makeCellRegisterClient(cfg);
    TEST_ASSERT(client->start(), "client started");
    TEST_ASSERT(wait_until([&] {
                    client->pump(now_ms());
                    return server.world->space_report_count() >= 1
                           && server.world->conflicted_space_count() == 0;
                }, 5000),
                "client self-reported applied view after admission");
    const auto* a7 = server.world->find_space_assignment(7);
    TEST_ASSERT(a7 != nullptr && a7->cell_id == 31 && a7->version == 1,
                "assignment matches reported view");
    client->stop();
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Restart e2e (world-reconciliation §5 batch C): in-process real-link restart of WorldApp --
// W1 claims/self-reports -> stop -> W2 restarts with the same journal and casts a new B epoch; after the cell redials and is admitted,
// 967 matches and the 962 gate opens when there is no conflict. Real endpoints restart, but World and the cell stay in the same test process,
// no external supervisor is introduced.
bool test_world_restart_e2e_and_negative_cases() {
    std::cout << "Running: test_world_restart_e2e_and_negative_cases..." << std::endl;
    namespace fs = std::filesystem;
    const fs::path journal_dir = "/tmp/apollo-cell-register-tests";
    fs::create_directories(journal_dir);
    const fs::path journal = journal_dir / "restart-e2e.txt";
    const fs::path lock = journal.string() + ".lock";
    fs::remove(journal);
    fs::remove(lock);
    {
        std::ofstream seed(journal, std::ios::binary);
        seed << "7|7\nA 7|7|1\nR 7\n";
    }
    WorldEnd w1;
    w1.config.worldJournalPath = journal.string();
    w1.config.assignSpaces = {{7, 0}};
    w1.config.m1AuthorityEpoch = 91;
    w1.config.cellExpiryMs = 200;
    w1.fixed_m1_port = 19877;
    TEST_ASSERT(w1.start(131), "w1 started");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    std::map<std::uint64_t, SpaceAssignFrame> assigns;
    g_assigns = &assigns;
    world_app::CellRegisterConfig cell_cfg;
    cell_cfg.world_host = "127.0.0.1";
    cell_cfg.world_port = w1.world->m1Link().listenPort();
    cell_cfg.cell_id = 7;
    cell_cfg.advertise_host = "127.0.0.1";
    cell_cfg.advertise_port = 8803;
    cell_cfg.start_epoch = 7;
    cell_cfg.route_json = kRouteJson;
    cell_cfg.heartbeat_ms = 20;
    auto cell = world_app::makeCellRegisterClient(cell_cfg);
    std::map<std::uint64_t, std::array<std::uint64_t, 3>> applied_assigns;
    std::mutex assigns_mutex;
    cell->setSpaceAssignListener([&applied_assigns, &assigns_mutex](
                                     const world_app::SpaceAssignRecord& rec) {
        std::lock_guard<std::mutex> lock(assigns_mutex);
        applied_assigns[rec.space_id] = {rec.version, rec.management_epoch,
                                          rec.assigned_cell_id};
    });
    TEST_ASSERT(cell->start(), "cell client dialed w1");
    RegisterReply r;
    TEST_ASSERT(wait_until([&] {
                    cell->pump(now_ms());
                    const auto state = cell->state();
                    r.accepted = state.accepted;
                    r.management_epoch = state.management_epoch;
                    return state.replies >= 1;
                }, 5000), "w1 admission");
    TEST_ASSERT(wait_until([&] {
                    cell->pump(now_ms());
                    std::lock_guard<std::mutex> lock(assigns_mutex);
                    return w1.world->space_report_count() >= 1
                           && w1.world->conflicted_space_count() == 0
                           && applied_assigns.count(7)
                           && applied_assigns[7][1] == 91;
                }, 5000), "w1 matched report and assignment gate opened");
    std::cout << "  w1 state: accepted=" << r.accepted
              << " epoch=" << r.management_epoch << std::endl;
    cell->stop();
    w1.stop();

    // W2 uses the same control-plane port; the client needs no endpoint change to really redial.
    WorldEnd w2;
    w2.config = w1.config;
    w2.config.worldJournalPath = journal.string();
    w2.config.assignSpaces = {{7, 0}};
    w2.config.m1AuthorityEpoch = 92;
    w2.config.cellExpiryMs = 200;
    w2.fixed_m1_port = 19877;
    TEST_ASSERT(w2.start(132), "w2 restarted from journal");
    TEST_ASSERT(w2.world->m1Link().listenPort() == 19877, "restart listened");
    cell_cfg.world_port = 19877;
    auto redial = world_app::makeCellRegisterClient(cell_cfg);
    redial->setSpaceAssignListener([&applied_assigns, &assigns_mutex](
                                     const world_app::SpaceAssignRecord& rec) {
        std::lock_guard<std::mutex> lock(assigns_mutex);
        applied_assigns[rec.space_id] = {rec.version, rec.management_epoch,
                                          rec.assigned_cell_id};
    });
    TEST_ASSERT(redial->start(), "cell client re-dialed w2");
    TEST_ASSERT(wait_until([&] {
                    redial->pump(now_ms());
                    const auto state = redial->state();
                    r.accepted = state.accepted;
                    r.management_epoch = state.management_epoch;
                    return state.replies >= 1;
                }, 5000), "redial admission");
    TEST_ASSERT(r.accepted && r.management_epoch == 92,
                "fresh B generation returned on redial");
    applied_assigns.clear();
    TEST_ASSERT(wait_until([&] {
                    redial->pump(now_ms());
                    return redial->linkUp();
                }, 5000), "redial link up before recovery assertions");
    TEST_ASSERT(wait_until([&] {
                    redial->pump(now_ms());
                    std::lock_guard<std::mutex> lock(assigns_mutex);
                    return w2.world->space_report_count() >= 1
                           && w2.world->conflicted_space_count() == 0
                           && redial->space_assign_count() == 1
                           && redial->state().management_epoch == 92;
                }, 10000), "967 matched and recovery gate opened");
    w2.stop();
    redial->stop();

    // Stale-lock breaking: after W2 releases normally, seed a foreign dead-pid lock; boot rewrites it with this process as owner.
    WorldEnd live_lock;
    live_lock.config.worldJournalPath = journal.string();
    {
        std::ofstream out(lock, std::ios::trunc);
        out << "999999:2020-01-01T00:00:00Z\n";
    }
    TEST_ASSERT(live_lock.start(133), "stale foreign lock is broken and boot continues");
    {
        std::ifstream in(lock);
        std::string owner;
        TEST_ASSERT(std::getline(in, owner), "stale lock owner replaced");
        TEST_ASSERT(owner.rfind(std::to_string(::getpid()) + ":", 0) == 0,
                    "boot records current owner after stale break");
    }
    live_lock.stop();

    // Live-lock boot refusal: seed a lock readable with the test process's own pid; the current process is indeed the live lock holder.
    {
        std::ofstream out(lock, std::ios::trunc);
        out << ::getpid() << ":2020-01-01T00:00:00Z\n";
    }
    WorldEnd active_lock;
    active_lock.config.worldJournalPath = journal.string();
    TEST_ASSERT(!active_lock.start(135), "live owner lock refuses replacement boot");
    fs::remove(lock);
    g_assigns = nullptr;

    // Empty-journal negative case: the journal is missing but a T watermark proves a cell once dialed in -> the whole pool freezes.
    fs::remove(journal);
    WorldEnd missing_journal;
    missing_journal.config.worldJournalPath = journal.string();
    missing_journal.config.assignSpaces = {{7, 0}};
    TEST_ASSERT(missing_journal.start(134), "missing journal with tombstone boots");
    std::map<std::uint64_t, SpaceAssignFrame> frozen_assigns;
    g_assigns = &frozen_assigns;
    CellEnd walk_in;
    TEST_ASSERT(dial_cell(missing_journal, walk_in, "cell-missing-journal"),
                "cell walked into missing journal world");
    TEST_ASSERT(register_roundtrip(walk_in, 5203, 82, 7, "127.0.0.1", 9402, 1, 10, 0,
                                   true, r), "walk-in registration roundtrip");
    TEST_ASSERT(r.accepted, "walk-in admission does not violate log rule");
    const auto* frozen = missing_journal.world->find_space_assignment(7);
    TEST_ASSERT(frozen == nullptr || frozen->cell_id == 0,
                "missing journal freezes all new assignment");
    TEST_ASSERT(wait_until([&] {
                    walk_in.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    return frozen_assigns.empty();
                }, 300), "no 962 declarations while evidence missing");

    g_assigns = nullptr;
    g_replies = nullptr;
    cell->stop();
    redial->stop();
    w1.stop();
    w2.stop();
    missing_journal.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Link-down suspect marking (L101 link-down suspicion slice): the control link breaks (peer TCP closed) -> the registry
// entry is marked suspect (gap table §line71: on a break, first mark suspect for reconciliation, do not immediately rebuild onto another end --
// this slice only lays down the mark and its clearing; reconciliation/rebuild constraints follow the existing expiry-release face); an ID-and-epoch-matching
// re-registration (admitted on 961 review) clears the suspect flag. Observation face suspect_cell_count (polling terms follow
// registered_cell_count).
bool test_cell_link_down_marks_suspect() {
    std::cout << "Running: test_cell_link_down_marks_suspect..." << std::endl;
    WorldEnd server;
    TEST_ASSERT(server.start(115), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;

    // Registration: cell 31 epoch 5 admitted, no suspicion
    CellEnd c1;
    TEST_ASSERT(dial_cell(server, c1, "cell-suspect-1"), "cell dialed");
    RegisterReply r;
    TEST_ASSERT(register_roundtrip(c1, 6101, 31, 5, "127.0.0.1", 9311, 1, 10, 0,
                                   true, r),
                "register reply arrived");
    TEST_ASSERT(r.accepted, "registered");
    TEST_ASSERT(server.world->registered_cell_count() == 1, "one registration");
    TEST_ASSERT(server.world->suspect_cell_count() == 0, "fresh entry not suspect");

    // Link break: LinkManager destructed -> TCP closed -> server pump reads EOF -> on_down -> suspect
    c1.manager.reset();
    TEST_ASSERT(wait_until([&] { return server.world->suspect_cell_count() == 1; },
                           3000),
                "link down marks suspect");
    const auto* reg = server.world->find_cell_registration(31);
    TEST_ASSERT(reg != nullptr && reg->suspect, "suspect visible on entry");

    // Same ID and epoch re-registration (walk-in redial after a link break): review-based admission clears the suspect mark
    CellEnd c2;
    TEST_ASSERT(dial_cell(server, c2, "cell-suspect-2"), "cell re-dialed");
    TEST_ASSERT(register_roundtrip(c2, 6102, 31, 5, "127.0.0.1", 9311, 1, 10, 0,
                                   true, r),
                "re-register reply arrived");
    TEST_ASSERT(r.accepted, "same-epoch walk-in accepted");
    TEST_ASSERT(wait_until([&] { return server.world->suspect_cell_count() == 0; },
                           3000),
                "verified re-admission clears suspect");
    reg = server.world->find_cell_registration(31);
    TEST_ASSERT(reg != nullptr && !reg->suspect, "entry clear after re-admit");
    TEST_ASSERT(reg->peer == "cell-suspect-2", "peer updated to new link");

    g_replies = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- dynamic-create assignment path (L134 still-missing batch; 970 -> 971, not a static pool assignment) ----------

bool test_cell_space_create_dynamic() {
    std::cout << "Running: test_cell_space_create_dynamic..." << std::endl;
    WorldEnd server;
    server.config.assignSpaces = {{7, 0}, {8, 0}};
    TEST_ASSERT(server.start(124), "world started with M1 port");
    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    std::map<std::uint64_t, SpaceCreateReply> create_replies;
    g_space_create_replies = &create_replies;
    std::map<std::uint64_t, SpaceAssignFrame> assigns;
    g_assigns = &assigns;

    RegisterReply reg;
    SpaceCreateReply c;
    CellEnd cell;
    TEST_ASSERT(dial_cell(server, cell, "cell-dyn"), "create cell dialed");
    TEST_ASSERT(
        register_roundtrip(cell, 8001, 51, 1, "127.0.0.1", 9208, 0, 10, 0, true, reg),
        "cell registered");

    // Request validity first: cell_id = 0 and an unregistered target are both rejected (code 1, no mint, no assignment).
    TEST_ASSERT(space_create_roundtrip(cell, 8002, 0, c), "invalid cell_id reply");
    TEST_ASSERT(c.code == world_app::kSpaceCreateRejectedCellUnfit && c.space_id == 0,
                "invalid cell_id code (no mint)");
    TEST_ASSERT(space_create_roundtrip(cell, 8003, 999, c), "unknown cell reply");
    TEST_ASSERT(c.code == world_app::kSpaceCreateRejectedCellUnfit && c.space_id == 0,
                "unknown cell code (no mint)");
    TEST_ASSERT(server.world->assigned_space_count() == 2,
                "rejections mint nothing (pool 7/8 claimed only)");

    // Qualified target: mint 9 (outside the pool, monotonic basis = max(7,8)+1) and assign it to 51; the 962 push creates the scene.
    TEST_ASSERT(space_create_roundtrip(cell, 8004, 51, c), "create reply delivered");
    TEST_ASSERT(c.code == world_app::kSpaceCreateOk && c.space_id == 9
                    && c.cell_id == 51,
                "minted space 9 owned by cell 51");
    const auto* a9 = server.world->find_space_assignment(9);
    TEST_ASSERT(a9 != nullptr && a9->cell_id == 51 && a9->version == 1,
                "authoritative assignment for minted space");
    TEST_ASSERT(wait_until([&] {
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    return assigns.count(9) && assigns[9].ready
                           && assigns[9].assigned_cell_id == 51;
                }, 3000),
                "962 push reaches cell for minted space");

    // Mint again: the monotonic id increases (10), the already minted 9 is not re-minted.
    TEST_ASSERT(space_create_roundtrip(cell, 8005, 51, c), "second create reply");
    TEST_ASSERT(c.code == world_app::kSpaceCreateOk && c.space_id == 10,
                "second mint is next id");

    // request_id = 0 reserved: the peer does not correlate it and stays silent (failure judged by timeout).
    TEST_ASSERT(cell.send_space_create(0, 51), "reserved request id sent");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (std::chrono::steady_clock::now() < deadline) {
        cell.pump();
        std::this_thread::sleep_for(10ms);
    }
    {
        std::lock_guard<std::mutex> lock(g_space_create_replies_mutex);
        TEST_ASSERT(create_replies.find(0) == create_replies.end(),
                    "reserved request id not replied");
    }

    g_replies = nullptr;
    g_space_create_replies = nullptr;
    g_assigns = nullptr;
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Dynamic minting across a restart (D-row replay): out-of-pool dynamic A rows are rebuilt as usual + the mint counter rises without re-minting +
// old out-of-pool rows without a D marker are still skipped (batch B reconciliation semantics preserved).
bool test_journal_dynamic_space_across_restart() {
    std::cout << "Running: test_journal_dynamic_space_across_restart..." << std::endl;
    namespace fs = std::filesystem;
    const fs::path journal_dir = "/tmp/apollo-cell-register-tests";
    fs::create_directories(journal_dir);  // The temporary directory does not create a pit ledger automatically: create it explicitly before writing to disk
    const fs::path journal = journal_dir / "journal-dynamic.txt";
    fs::remove(journal);
    // Seed an empty journal at first boot (same convention as journal-v2/restart-e2e): a missing file would be trimmed into
    // "journalMissingAtBoot_" -> the first cell dialing in freezes the whole pool (missing-evidence verdict),
    // but this is a genuine first boot -- an existing empty file means no "missing evidence", so minting and claiming proceed as usual.
    {
        std::ofstream seed(journal, std::ios::binary);
        seed << "";
    }

    std::map<std::uint64_t, RegisterReply> replies;
    g_replies = &replies;
    std::map<std::uint64_t, SpaceCreateReply> create_replies;
    g_space_create_replies = &create_replies;
    std::map<std::uint64_t, SpaceAssignFrame> assigns;
    g_assigns = &assigns;
    RegisterReply r;
    SpaceCreateReply c;

    // W1: the pool holds {61}, cell 71 claims 61; dynamic mint 62 (out of pool, D+A rows on disk).
    WorldEnd w1;
    w1.config.worldJournalPath = journal.string();
    w1.config.assignSpaces = {{61, 0}};
    w1.config.cellExpiryMs = 5000;  // This section is not about expiry (it stops and is collected immediately)
    TEST_ASSERT(w1.start(125), "w1 started with journal");
    CellEnd c1;
    TEST_ASSERT(dial_cell(w1, c1, "cell-dynw1"), "cell 71 dialed w1");
    TEST_ASSERT(register_roundtrip(c1, 8201, 71, 1, "127.0.0.1", 9301, 1, 10, 0, true, r),
                "cell 71 fresh admission");
    TEST_ASSERT(space_create_roundtrip(c1, 8202, 71, c), "dynamic create reply");
    TEST_ASSERT(c.code == world_app::kSpaceCreateOk && c.space_id == 62
                    && c.cell_id == 71,
                "minted 62 (outside pool 61)");
    {
        std::ifstream in(journal, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        TEST_ASSERT(text.find("\nD 62\n") != std::string::npos,
                    "D row for 62 on disk");
        TEST_ASSERT(text.find("\nA 62|71|1\n") != std::string::npos,
                    "A row 62 on disk");
    }
    w1.stop();

    // Simulate an old A row for a static Space removed from the pool (no D marker): the load should skip it (batch B reconciliation semantics).
    {
        std::ofstream out(journal, std::ios::app | std::ios::binary);
        out << "A 99|71|1\n";
    }

    // W2 restart: dynamic 62 rebuilt as usual (D row); 99 skipped (no D marker); the mint counter rises
    // to max(pool union D union A) + 1 = 100 (including the skipped 99, so a mint cannot collide with a reused static id).
    WorldEnd w2;
    w2.config.worldJournalPath = journal.string();
    w2.config.assignSpaces = {{61, 0}};
    w2.config.cellExpiryMs = 5000;
    TEST_ASSERT(w2.start(126), "w2 restarted with journal");
    const auto* d62 = w2.world->find_space_assignment(62);
    TEST_ASSERT(d62 != nullptr && d62->cell_id == 71 && d62->version == 1,
                "dynamic space reseeded from D+A rows");
    TEST_ASSERT(w2.world->find_space_assignment(99) == nullptr,
                "removed-pool space still skipped (no D marker)");
    CellEnd c2;
    TEST_ASSERT(dial_cell(w2, c2, "cell-dynw2"), "cell 71 dialed w2");
    TEST_ASSERT(register_roundtrip(c2, 8203, 71, 1, "127.0.0.1", 9301, 1, 10, 0, true, r),
                "cell 71 re-admitted");
    // Push on re-registration: dynamic 62 belongs to this cell -> 962 ready=1 refresh (out-of-pool Spaces are pushed too).
    TEST_ASSERT(wait_until([&] {
                    c2.pump();
                    std::lock_guard<std::mutex> lock(g_assigns_mutex);
                    return assigns.count(62) && assigns[62].ready
                           && assigns[62].assigned_cell_id == 71
                           && assigns[62].version == 1;
                }, 3000),
                "dynamic space refreshed to owner after restart");
    TEST_ASSERT(space_create_roundtrip(c2, 8204, 71, c), "post-restart create reply");
    // Counter rise max(pool union D union A) + 1: the A rows include a skipped out-of-pool old record (99) -> the next mint is
    // 100 (> 99 avoids colliding with a reused static id; > 62 avoids re-minting an already minted dynamic id).
    TEST_ASSERT(c.code == world_app::kSpaceCreateOk && c.space_id > 99,
                "mint resumes above restored dynamic and removed-pool ids");
    const auto* d_mint = w2.world->find_space_assignment(c.space_id);
    TEST_ASSERT(d_mint != nullptr && d_mint->cell_id == 71 && d_mint->version == 1,
                "post-restart mint assigned");
    w2.stop();

    g_replies = nullptr;
    g_space_create_replies = nullptr;
    g_assigns = nullptr;
    std::cout << "  PASSED" << std::endl;
    return true;
}

} // namespace

// ---------- production client: squad validation wire face (acceptance reroute batch) ----------
// 972 upstream emission on the registration connection — the World relay
// intake counter is the wire evidence; request_id 0 = silent skip (no
// counter move, 0 reserved). 973/976 listener dispatch rides the real
// relay wire (world squad relay test) and the flag-on full chain (squad
// wire e2e) — not duplicated here.
bool test_production_client_squad_validation_send() {
    std::cout << "Running: test_production_client_squad_validation_send..."
              << std::endl;
    WorldEnd server;
    server.config.squadValidationBasePeer = "base-squad-1";  // relay on (no Base dialed in)
    TEST_ASSERT(server.start(118), "world started");
    auto* m1 = &server.world->m1Link();

    world_app::CellRegisterConfig cfg;
    cfg.world_host = "127.0.0.1";
    cfg.world_port = server.world->m1Link().listenPort();
    cfg.cell_id = 41;
    cfg.advertise_host = "127.0.0.1";
    cfg.advertise_port = 8810;
    cfg.start_epoch = 9;
    cfg.route_json = kRouteJson;
    cfg.heartbeat_ms = 40;
    auto client = world_app::makeCellRegisterClient(cfg);
    TEST_ASSERT(client->start(), "client started");
    TEST_ASSERT(wait_until([&] {
                    client->pump(now_ms());
                    return client->state().replies >= 1;
                }, 5000),
                "first registration");

    // Guard: request_id 0 reserved = silent skip, no counter move.
    const auto before = m1->squadRelayValidationsIn();
    client->sendSquadValidationRequest(0, 5, 9, 41, "100,101");
    client->pump(now_ms());
    TEST_ASSERT(m1->squadRelayValidationsIn() == before, "id 0 skipped silently");

    // Real emission: 972 reaches the World relay intake; with no Base peer
    // online the forward miss is a counted drop (dumb pipe, no retry).
    client->sendSquadValidationRequest(1, 5, 9, 41, "100,101");
    TEST_ASSERT(wait_until([&] {
                    client->pump(now_ms());
                    return m1->squadRelayValidationsIn() == before + 1;
                }, 5000),
                "972 reached the relay intake");
    TEST_ASSERT(wait_until([&] { return m1->squadRelayDrops() >= 1; }, 5000),
                "forward miss counted as drop");

    client->stop();
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

int main() {
#if defined(_WIN32)
    std::cout << "SKIP: cell register e2e requires POSIX TCP\n";
    return 0;
#else
    const bool ok = test_cell_register_lifecycle()
                    && test_cell_register_invalid_and_reserved()
                    && test_cell_register_malformed_rejected()
                    && test_production_client_registers_and_redials()
                    && test_production_client_invalid_config()
                    && test_cell_heartbeat_and_expiry()
                    && test_cell_space_assignment()
                    && test_intent_routing_by_space()
                    && test_space_assignment_readiness()
                    && test_space_assignment_load_balance()
                    && test_space_assignment_capability_filter()
                    && test_cell_register_compat_adjudication()
                    && test_cell_register_credential()
                    && test_cell_register_credential_compat_legacy()
                    && test_cell_register_compat_whitelist()
                    && test_cell_retire_and_reclaim()
                    && test_cell_retire_management_command()
                    && test_cell_space_create_dynamic()
                    && test_journal_dynamic_space_across_restart()
                    && test_production_client_space_assign_listener()
                    && test_grace_freeze_and_readmit()
                    && test_cell_freeze_timeline_lease_and_recovery()
                    && test_production_client_incompat_freeze()
                    && test_stale_epoch_watermark_isolation()
                    && test_space_release_and_reclaim()
                    && test_revived_cell_reclaims_and_reconciles()
                    && test_watermark_journal_persists_across_restart()
                    && test_journal_v2_assignment_state_across_restart()
                    && test_journal_owner_boot_basis_window()
                    && test_journal_v2_write_ahead_gates_declaration()
                    && test_cell_space_report_adjudication()
                    && test_production_client_space_report()
                    && test_world_restart_e2e_and_negative_cases()
                    && test_cell_link_down_marks_suspect()
                    && test_production_client_squad_validation_send();
    if (!ok || g_failures != 0) {
        std::cout << "CELL REGISTER TESTS FAILED (" << g_failures << ")" << std::endl;
        return 1;
    }
    std::cout << "ALL CELL REGISTER TESTS PASSED" << std::endl;
    return 0;
#endif
}
