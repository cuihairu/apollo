// Gateway M1 egress tests (M1 upper-layer wiring batch - 2b-iii):
//   1. Five-family legacy world frames -> contract wire forwarding (field-mirror assertions + request_id assignment)
//   2. 929 reply round-trip -> pending correlation reclamation (acked count + ledger cleared)
//   3. Reply timeout sweep (timed_out reclamation + late replies do not corrupt accounting)
//   4. Dropping non-forwardable families (truncated frames / PING / disconnect notifications - same dead-observation surface as the legacy link)
//   4b. Valid frame header with corrupt body bytes: body decode throws on the pump tick = drop without terminating the pump thread
//   5. Handoff mailbox overflow drop at capacity
//   6. Missing route table = assembly degraded visibility
//   7. Full-chain e2e: real client socket -> gateway ingress -> M1 egress -> real WorldApp M1
//      receiver -> accept and execute -> delayed 929 reply round-trip -> egress correlation reclamation
// Client side = bare LinkManager (framing helper reuses the link surface; frame format is part of the contract under test).

#include "gateway/config.hpp"
#include "gateway/gateway_server.hpp"
#include "gateway/m1_egress.hpp"
#include "world_app/world_app.hpp"
#include "cell_host.hpp"
#include "apollo/core/log/log_manager.h"
#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/linktrace/envelope.hpp"
#include "apollo/net/linktrace/span_emitter.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"

#if !defined(_WIN32)

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#define TEST_ASSERT(cond, msg) \
    do { \
        if (!(cond)) { \
            std::cerr << "  FAILED: " << msg << " at line " << __LINE__ << std::endl; \
            return false; \
        } \
    } while (0)

namespace {

namespace link = apollo::net::link;
namespace trace = apollo::net::trace;
namespace wire = apollo::net::wire;

using apollo::contract::gen::MsgId;
using gateway::M1Egress;
using gateway::M1EgressConfig;
using gateway::makeM1Egress;

constexpr std::uint16_t id_of(MsgId id) {
    return static_cast<std::uint16_t>(id);
}

const char* kRouteJson = APOLLO_GATEWAY_CONTRACT_ROUTE_JSON;

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

bool load_route(link::RouteTable& table) {
    std::ifstream in(kRouteJson, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
#if APOLLO_NET_LINK_HAS_JSON
    return link::load_route_table_json(buffer.str(), table);
#else
    (void)table;
    return false;
#endif
}

// link frame packing (client stream frame format is part of the contract under test; framing helper reuses the link surface)
std::vector<std::uint8_t> frame_bytes(std::uint32_t seq, std::uint8_t flags,
                                      const std::vector<std::uint8_t>& payload) {
    std::vector<std::uint8_t> out;
    link::append_frame(out, seq, flags, payload);
    return out;
}

// Blocking test client (standalone implementation, does not reuse the code under test's send/receive path; send side only)
class SendClient {
public:
    ~SendClient() { close(); }

    bool connect(const std::string& host, std::uint16_t port) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) {
            return false;
        }
        timeval tv{};
        tv.tv_sec = 10;  // per-receive timeout: guards against CI hangs
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        ::sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1 ||
            ::connect(fd_, reinterpret_cast<::sockaddr*>(&addr), sizeof addr) != 0) {
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        return true;
    }

    void sendAll(const std::vector<std::uint8_t>& bytes) {
        std::size_t off = 0;
        while (off < bytes.size()) {
            const ssize_t n = ::send(fd_, bytes.data() + off, bytes.size() - off, 0);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                return;
            }
            off += static_cast<std::size_t>(n);
        }
    }

    void close() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

private:
    int fd_ = -1;
};

// Stub WorldApp M1 receiver (bare LinkManager, passive endpoint): records five-family intents and replies with 929 on demand.
// 932 dual acceptance (P3-3 semantic-layer batch): envelope unwrap -> inner family recorded + trace carry-through made visible
// (bare records have wrapped=false and an all-zero trace).
struct IntentRecord {
    std::uint16_t contract_id{0};  // inner intent id (after 932 unwrap)
    std::uint64_t request_id{0};
    std::uint64_t session_id{0};
    std::vector<wire::FieldValue> fields;
    bool wrapped{false};
    trace::TraceContext trace{};
    std::uint64_t cell_id{0};    // L122 envelope routing hint (owning cell)
    std::uint64_t space_id{0};   // L122 envelope routing hint (owning space)
};

class FakeCell {
public:
    explicit FakeCell(std::uint16_t port = 0, std::uint64_t epoch = 0) {
        link::LinkManagerConfig mc;
        mc.self_name = "world";
        mc.authority_epoch = epoch;
        route_ok_ = load_route(table_);
        if (route_ok_) {
            mc.route_version = link::route_version_from_hash(table_.schema_hash());
        }
        manager_ = std::make_unique<link::LinkManager>(mc);

        link::EndpointConfig ep;
        ep.name = "gateway";
        ep.host = "127.0.0.1";
        ep.port = port;
        ep.role = link::EndpointRole::kPassive;
        added_ = manager_->add_endpoint(ep);
        if (added_) {
            // Dispatch assembly follows peer online state (fan-out surface: addresses are stable after the link-object callback)
            manager_->set_peer_listener([this](link::InterServerLink& peer) {
                auto& dispatcher = peer.dispatcher();
                if (route_ok_) {
                    dispatcher.set_route_table(&table_);
                }
                dispatcher.allow_domain("internal");
                for (const std::uint16_t id :
                     {id_of(MsgId::cell_create_entity), id_of(MsgId::cell_destroy_entity),
                      id_of(MsgId::cell_entity_move), id_of(MsgId::cell_cross_border),
                      id_of(MsgId::cell_skill_cast)}) {
                    dispatcher.set_handler(id,
                                           [this, id](std::uint16_t, const std::uint8_t* data,
                                                      std::size_t size) {
                                               record(id, data, size);
                                           });
                }
                dispatcher.set_handler(id_of(MsgId::internal_envelope),
                                       [this](std::uint16_t, const std::uint8_t* data,
                                              std::size_t size) {
                                           record_envelope(data, size);
                                       });
            });
        }
    }

    bool healthy() const { return route_ok_ && added_; }

    std::uint16_t listen_port() const {
        return manager_ ? manager_->endpoint_port("gateway") : 0;
    }

    void pump(std::uint64_t now) {
        if (manager_) {
            manager_->pump(now);
        }
    }

    void record(std::uint16_t contract_id, const std::uint8_t* data, std::size_t size) {
        std::vector<wire::FieldValue> fields;
        if (!wire::decode_payload(contract_id, data, size, fields) || fields.size() < 2) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        records_.push_back(IntentRecord{contract_id,
                                        static_cast<std::uint64_t>(fields[0].integer),
                                        static_cast<std::uint64_t>(fields[1].integer),
                                        std::move(fields)});
    }

    void record_envelope(const std::uint8_t* data, std::size_t size) {
        trace::EnvelopeFields env;
        if (!trace::unpack_envelope(data, size, env)) {
            return;
        }
        std::uint16_t inner_id = 0;
        const std::uint8_t* body = nullptr;
        std::size_t body_size = 0;
        if (!trace::split_payload(env.payload, inner_id, body, body_size)) {
            return;
        }
        std::vector<wire::FieldValue> fields;
        if (!wire::decode_payload(inner_id, body, body_size, fields) || fields.size() < 2) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        records_.push_back(IntentRecord{inner_id,
                                        static_cast<std::uint64_t>(fields[0].integer),
                                        static_cast<std::uint64_t>(fields[1].integer),
                                        std::move(fields), true, env.trace,
                                        env.cell_id, env.space_id});
    }

    std::vector<IntentRecord> records() {
        std::lock_guard<std::mutex> lock(mutex_);
        return records_;
    }

    std::size_t count() {
        std::lock_guard<std::mutex> lock(mutex_);
        return records_.size();
    }

    // Reply with 929 (code 0 / specified value; bare payload, send wraps it in an id envelope)
    bool ack(std::uint64_t request_id, std::int32_t code) {
        auto* gw = manager_ ? manager_->link("gateway") : nullptr;
        if (gw == nullptr) {
            return false;
        }
        std::vector<wire::FieldValue> fields(3);
        fields[0].integer = static_cast<std::int64_t>(request_id);
        fields[1].integer = code;
        fields[2].text = "";
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(id_of(MsgId::cell_intent_ack), fields, payload)) {
            return false;
        }
        (void)gw->send(id_of(MsgId::cell_intent_ack), payload.data(), payload.size(),
                       link::SendClass::kReliable);
        return true;
    }

    // Reply code 0 to every recorded intent
    std::size_t ack_all() {
        const auto snapshot = records();
        std::size_t n = 0;
        for (const auto& r : snapshot) {
            if (ack(r.request_id, 0)) {
                ++n;
            }
        }
        return n;
    }

    // Send a 939 frame downstream to the client (939 round-trip over the L122 direct link)
    bool deliver(std::uint64_t session_id, std::uint32_t gateway_id,
                 const std::vector<std::uint8_t>& payload) {
        auto* gw = manager_ ? manager_->link("gateway") : nullptr;
        if (gw == nullptr) {
            return false;
        }
        std::vector<wire::FieldValue> fields(3);
        fields[0].integer = static_cast<std::int64_t>(session_id);
        fields[1].integer = static_cast<std::int64_t>(gateway_id);
        fields[2].bytes = payload;
        std::vector<std::uint8_t> p;
        if (!wire::encode_payload(id_of(MsgId::client_deliver), fields, p)) {
            return false;
        }
        (void)gw->send(id_of(MsgId::client_deliver), p.data(), p.size(),
                       link::SendClass::kReliable);
        return true;
    }

private:
    link::RouteTable table_;
    bool route_ok_{false};
    bool added_{false};
    std::unique_ptr<link::LinkManager> manager_;
    std::mutex mutex_;
    std::vector<IntentRecord> records_;
};

// Wait while pumping both ends (egress and stub cell tick every 10 ms; return as soon as the condition holds)
template <typename Pred>
bool pump_both(M1Egress& egress, FakeCell& cell, Pred&& done, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto now = now_ms();
        egress.pump(now);
        cell.pump(now);
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    egress.pump(now_ms());
    cell.pump(now_ms());
    return done();
}

// Sample five-family legacy world frames (session 77)
std::vector<std::vector<std::uint8_t>> five_family_frames() {
    namespace protocol = apollo::protocol;
    std::vector<std::vector<std::uint8_t>> frames;

    protocol::CellCreateEntity create;
    create.entityId = 42;
    create.entityType = static_cast<protocol::EntityType>(3);
    create.spaceId = 7;
    create.position = protocol::Position(1.5f, 2.5f, 3.5f);
    frames.push_back(protocol::MessageCodec::encode(create, 77));

    protocol::CellDestroyEntity destroy;
    destroy.entityId = 99;
    frames.push_back(protocol::MessageCodec::encode(destroy, 77));

    protocol::CellEntityMove move;
    move.entityId = 5;
    move.oldPos = protocol::Position(1.0f, 2.0f, 3.0f);
    move.newPos = protocol::Position(4.0f, 5.0f, 6.0f);
    frames.push_back(protocol::MessageCodec::encode(move, 77));

    protocol::CellCrossBorder border;
    border.entityId = 8;
    border.fromSpace = 1;
    border.toSpace = 2;
    border.position = protocol::Position(9.0f, 9.0f, 9.0f);
    frames.push_back(protocol::MessageCodec::encode(border, 77));

    protocol::CombatSkillCast skill;
    skill.casterId = 10;
    skill.targetId = 11;
    skill.skillId = 77;
    skill.casterPos = protocol::Position(1.0f, 1.0f, 1.0f);
    skill.targetPos = protocol::Position(2.0f, 2.0f, 2.0f);
    frames.push_back(protocol::MessageCodec::encode(skill, 77));

    return frames;
}

bool expect_field(const wire::FieldValue& f, std::int64_t v, const char* what) {
    if (f.integer != v) {
        std::cerr << "  FAILED: field " << what << " = " << f.integer << " want " << v
                  << std::endl;
        return false;
    }
    return true;
}

bool expect_real(const wire::FieldValue& f, double v, const char* what) {
    if (f.real != v) {
        std::cerr << "  FAILED: field " << what << " = " << f.real << " want " << v
                  << std::endl;
        return false;
    }
    return true;
}

//------------------------------------------------------------------------------

bool test_egress_forwards_five_families() {
    std::cout << "Running: test_egress_forwards_five_families..." << std::endl;

    FakeCell cell;
    TEST_ASSERT(cell.healthy(), "fake cell assembled");
    TEST_ASSERT(cell.listen_port() != 0, "fake cell listening");

    M1EgressConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = cell.listen_port();
    cfg.route_json = kRouteJson;
    auto egress = makeM1Egress(cfg);
    TEST_ASSERT(egress->start(), "egress started");
    TEST_ASSERT(egress->forwardIntent(77, {1, 2, 3}) == false, "short frame rejected");

    const auto frames = five_family_frames();
    for (const auto& f : frames) {
        TEST_ASSERT(egress->forwardIntent(77, f), "family frame accepted");
    }
    TEST_ASSERT(egress->unforwardableFrames() == 1, "short frame counted");

    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 5; }, 5000),
                "all five intents reached fake cell");
    TEST_ASSERT(egress->sentIntents() == 5, "five sent");
    TEST_ASSERT(egress->pendingAcks() == 5, "five pending");
    TEST_ASSERT(egress->worldConnected(), "link up");

    const auto records = cell.records();
    TEST_ASSERT(records.size() == 5, "five recorded");
    for (std::size_t i = 0; i < 5; ++i) {
        TEST_ASSERT(records[i].session_id == 77, "session passthrough");
        TEST_ASSERT(records[i].request_id == i + 1, "request_id monotonic from 1");
    }
    TEST_ASSERT(records[0].contract_id == id_of(MsgId::cell_create_entity), "create id");
    if (!expect_field(records[0].fields[2], 42, "entity") ||
        !expect_field(records[0].fields[3], 3, "entity_type") ||
        !expect_field(records[0].fields[4], 7, "space") ||
        !expect_real(records[0].fields[5], 1.5, "pos_x") ||
        !expect_real(records[0].fields[6], 2.5, "pos_y") ||
        !expect_real(records[0].fields[7], 3.5, "pos_z")) {
        return false;
    }
    TEST_ASSERT(records[1].contract_id == id_of(MsgId::cell_destroy_entity), "destroy id");
    if (!expect_field(records[1].fields[2], 99, "entity")) {
        return false;
    }
    TEST_ASSERT(records[2].contract_id == id_of(MsgId::cell_entity_move), "move id");
    if (!expect_field(records[2].fields[2], 5, "entity") ||
        !expect_real(records[2].fields[3], 1.0, "old_x") ||
        !expect_real(records[2].fields[8], 6.0, "new_z")) {
        return false;
    }
    TEST_ASSERT(records[3].contract_id == id_of(MsgId::cell_cross_border), "border id");
    if (!expect_field(records[3].fields[2], 8, "entity") ||
        !expect_field(records[3].fields[3], 1, "from") ||
        !expect_field(records[3].fields[4], 2, "to")) {
        return false;
    }
    TEST_ASSERT(records[4].contract_id == id_of(MsgId::cell_skill_cast), "skill id");
    if (!expect_field(records[4].fields[2], 10, "caster") ||
        !expect_field(records[4].fields[3], 11, "target") ||
        !expect_field(records[4].fields[4], 77, "skill")) {
        return false;
    }

    // 929 round-trip -> correlation reclamation
    TEST_ASSERT(cell.ack_all() == 5, "five acks sent");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return egress->ackedIntents() == 5; }, 5000),
                "all acks resolved");
    TEST_ASSERT(egress->pendingAcks() == 0, "pending drained");
    TEST_ASSERT(egress->failedAcks() == 0, "no failed acks");

    egress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Frames already executed but lacking a business reply must not be re-executed in a new World epoch; frames not yet
// sent when the connection drops are delivered in their original acceptance order. Uses a real loopback TCP link with distinct-epoch handshakes.
bool test_egress_restart_does_not_replay_ambiguous_requests() {
    auto old_world = std::make_unique<FakeCell>(0, 101);
    TEST_ASSERT(old_world->healthy(), "old world assembled");
    const auto port = old_world->listen_port();
    M1EgressConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = port;
    cfg.route_json = kRouteJson;
    cfg.ack_timeout_ms = 30000;
    auto egress = makeM1Egress(cfg);
    TEST_ASSERT(egress->start(), "egress started");
    const auto frames = five_family_frames();
    TEST_ASSERT(egress->forwardIntent(91, frames[0]), "old request accepted");
    TEST_ASSERT(pump_both(*egress, *old_world,
                         [&] { return old_world->count() == 1; }, 5000),
                "old request executed without business ack");
    TEST_ASSERT(egress->pendingAcks() == 1, "old result remains ambiguous");
    old_world.reset();
    const auto deadline = now_ms() + 3000;
    while (egress->worldConnected() && now_ms() < deadline) {
        egress->pump(now_ms());
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    TEST_ASSERT(!egress->worldConnected(), "old connection closed");
    const auto sent = egress->sentIntents();
    TEST_ASSERT(egress->forwardIntent(92, frames[0]), "unsent create queued");
    TEST_ASSERT(egress->forwardIntent(92, frames[1]), "unsent destroy queued");
    egress->pump(now_ms());
    TEST_ASSERT(egress->sentIntents() == sent, "disconnected inbox stays unsent");
    FakeCell new_world(port, 202);
    TEST_ASSERT(new_world.healthy(), "new world listening at same address");
    TEST_ASSERT(pump_both(*egress, new_world,
                         [&] { return new_world.count() >= 2; }, 8000),
                "unsent inbox delivered after restart");
    pump_both(*egress, new_world, [] { return false; }, 150);
    const auto received = new_world.records();
    TEST_ASSERT(received.size() == 2, "ambiguous old operation never replayed");
    TEST_ASSERT(received[0].session_id == 92 && received[1].session_id == 92,
                "only new inbox frames delivered");
    TEST_ASSERT(received[0].contract_id == id_of(MsgId::cell_create_entity) &&
                    received[1].contract_id == id_of(MsgId::cell_destroy_entity),
                "unsent inbox preserves request order");
    TEST_ASSERT(egress->pendingAcks() == 3, "all unresolved results observable");
    egress->pump(now_ms() + cfg.ack_timeout_ms + 1);
    TEST_ASSERT(egress->pendingAcks() == 0 && egress->timedOutIntents() == 3,
                "unresolved requests expire through timeout accounting");
    egress->stop();
    return true;
}

bool test_egress_timeout_sweep() {
    std::cout << "Running: test_egress_timeout_sweep..." << std::endl;

    FakeCell cell;
    TEST_ASSERT(cell.healthy(), "fake cell assembled");

    M1EgressConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = cell.listen_port();
    cfg.route_json = kRouteJson;
    cfg.ack_timeout_ms = 300;
    auto egress = makeM1Egress(cfg);
    TEST_ASSERT(egress->start(), "egress started");

    const auto frames = five_family_frames();
    TEST_ASSERT(egress->forwardIntent(9, frames[0]), "first accepted");
    TEST_ASSERT(egress->forwardIntent(9, frames[1]), "second accepted");
    // Delivery surface waits for real arrival (reliable sends are accepted and queued even when the link is down, so a predicate that only checks sent
// gives a false green without a connection - the late-reply case needs an actually registered peer to echo back)
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 2; }, 5000),
                "two delivered");
    TEST_ASSERT(cell.count() == 2, "two at cell");

    // Fast-forward the clock past the sweep threshold: pending reclaimed + counted
    egress->pump(now_ms() + 400);
    TEST_ASSERT(egress->timedOutIntents() == 2, "both timed out");
    TEST_ASSERT(egress->pendingAcks() == 0, "pending swept");
    TEST_ASSERT(egress->ackedIntents() == 0, "nothing acked yet");

    // Late reply: no outstanding entry to clear, no accounting corruption and no crash
    TEST_ASSERT(cell.ack(1, 0), "late ack sent");
    pump_both(*egress, cell, [] { return false; }, 100);
    TEST_ASSERT(egress->ackedIntents() == 0, "late ack not counted");

    egress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_egress_unforwardable_frames() {
    std::cout << "Running: test_egress_unforwardable_frames..." << std::endl;

    FakeCell cell;
    TEST_ASSERT(cell.healthy(), "fake cell assembled");

    M1EgressConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = cell.listen_port();
    cfg.route_json = kRouteJson;
    auto egress = makeM1Egress(cfg);
    TEST_ASSERT(egress->start(), "egress started");

    // Truncated frames / PING / disconnect notifications: none are in the M1 forwarding surface (outside the five-family whitelist)
    TEST_ASSERT(egress->forwardIntent(1, {0x01, 0x02, 0x03}) == false, "short frame");
    apollo::protocol::Ping ping;
    ping.timestamp = 1;
    TEST_ASSERT(egress->forwardIntent(1, apollo::protocol::MessageCodec::encode(ping, 1)) ==
                    false,
                "ping not forwardable");
    apollo::protocol::GatewayClientDisconnect disconnect;
    disconnect.sessionId = 1;
    disconnect.playerId = 1;
    disconnect.normalClose = true;
    TEST_ASSERT(egress->forwardIntent(
                    1, apollo::protocol::MessageCodec::encode(disconnect)) == false,
                "disconnect notify not forwardable");
    TEST_ASSERT(egress->unforwardableFrames() == 3, "three counted");

    // Control: intent families are forwarded as usual
    const auto frames = five_family_frames();
    TEST_ASSERT(egress->forwardIntent(1, frames[0]), "family frame accepted");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 1; }, 5000),
                "only family frame reached cell");
    TEST_ASSERT(egress->sentIntents() == 1, "one sent");

    egress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_egress_corrupt_body_frame() {
    std::cout << "Running: test_egress_corrupt_body_frame..." << std::endl;

    FakeCell cell;
    TEST_ASSERT(cell.healthy(), "fake cell assembled");

    M1EgressConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = cell.listen_port();
    cfg.route_json = kRouteJson;
    auto egress = makeM1Egress(cfg);
    TEST_ASSERT(egress->start(), "egress started");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return egress->worldConnected(); }, 5000),
                "link up");

    // Client truncated frame: valid header (intent-family id passes the acceptance whitelist) but a shortened body -
// the length check during body decode on the pump tick throws std::runtime_error: increment the drop count, do not terminate the host pump thread.
    apollo::protocol::CellCreateEntity create;
    create.entityId = 7;
    create.entityType = static_cast<apollo::protocol::EntityType>(1);
    create.spaceId = 5;
    create.position = apollo::protocol::Position(1.0f, 2.0f, 3.0f);
    auto corrupt = apollo::protocol::MessageCodec::encode(create, 5);
    corrupt.resize(sizeof(apollo::protocol::MessageHeader) + 3);  // Full header retained, body truncated

    TEST_ASSERT(egress->forwardIntent(5, corrupt), "corrupt family frame accepted");
    egress->pump(now_ms());
    cell.pump(now_ms());
    TEST_ASSERT(cell.count() == 0, "corrupt frame not forwarded");
    TEST_ASSERT(egress->unforwardableFrames() == 1, "corrupt frame landed");
    TEST_ASSERT(egress->sentIntents() == 0, "nothing sent");

    // Control group: valid frames of the same family still forward (the bad frame did not pollute the acceptance/pump surface).
    const auto frames = five_family_frames();
    TEST_ASSERT(egress->forwardIntent(5, frames[0]), "healthy frame accepted");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 1; }, 5000),
                "healthy frame reached cell");
    TEST_ASSERT(egress->sentIntents() == 1, "healthy frame sent");

    egress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_egress_inbox_overflow() {
    std::cout << "Running: test_egress_inbox_overflow..." << std::endl;

    FakeCell cell;
    TEST_ASSERT(cell.healthy(), "fake cell assembled");

    M1EgressConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = cell.listen_port();
    cfg.route_json = kRouteJson;
    cfg.inbox_cap = 4;
    auto egress = makeM1Egress(cfg);
    TEST_ASSERT(egress->start(), "egress started");

    const auto frames = five_family_frames();
    // Deliver six items back-to-back without pumping: four enter the mailbox, two drop on overflow (same dead-observation surface as the legacy link)
    for (int i = 0; i < 6; ++i) {
        const auto accepted = egress->forwardIntent(1, frames[static_cast<std::size_t>(i % 5)]);
        TEST_ASSERT(accepted == (i < 4), "inbox cap enforced");
    }
    TEST_ASSERT(egress->unforwardableFrames() == 2, "overflow counted");

    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 4; }, 5000),
                "inbox drained");
    TEST_ASSERT(egress->sentIntents() == 4, "four sent");

    egress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_egress_route_table_missing() {
    std::cout << "Running: test_egress_route_table_missing..." << std::endl;

    M1EgressConfig cfg;
    cfg.route_json = "";  // Missing entry = assembly degraded visibility (whether to refuse startup is the caller's call)
    auto egress = makeM1Egress(cfg);
    TEST_ASSERT(egress->start() == false, "start fails on empty route json");
    TEST_ASSERT(egress->forwardIntent(1, {1, 2, 3}) == false, "degraded egress drops");

    std::cout << "  PASSED" << std::endl;
    return true;
}

//------------------------------------------------------------------------------

bool test_gateway_cell_e2e() {
    std::cout << "Running: test_gateway_cell_e2e..." << std::endl;

    // Real cell: M1 receiver (passive) + acceptance queue + tick execution + delayed reply
    world_app::WorldAppConfig worldConfig;
    worldConfig.host = "127.0.0.1";
    worldConfig.tickRateMs = 20;
    worldConfig.m1Port = 0;
    worldConfig.m1RouteJson = kRouteJson;
    world_app::WorldApp worldApp(worldConfig);
    worldApp.start();
    TEST_ASSERT(worldApp.m1Link().listenPort() != 0, "WorldApp M1 listening");
    // Slice 3: simulated executor is independent - CellHost registers with World and intents are forwarded over the registered connection.
    cell_test::CellHost cell;
    cell.config = worldConfig;
    TEST_ASSERT(cell.start(worldApp.m1Link().listenPort(), 21, 0,
                           &worldApp.m1Link()),
                "cell host started");
    cell.set_world_link(&worldApp.m1Link());
    cell.pump_until_registered();
    TEST_ASSERT(cell.registered(), "cell registered with world");

    // Real gateway: M1 egress targets the cell, ingress uses a real TCP listener
    gateway::GatewayConfig gwCfg;
    gwCfg.host = "127.0.0.1";
    gwCfg.port = 0;
    gwCfg.worldM1Host = "127.0.0.1";
    gwCfg.worldM1Port = worldApp.m1Link().listenPort();
    gwCfg.worldM1RouteJson = kRouteJson;
    gwCfg.sessionTimeoutMs = 60000;
    gwCfg.heartbeatCheckIntervalMs = 50;
    gateway::GatewayServer gw(gwCfg);
    gw.start();
    TEST_ASSERT(gw.listenPort() != 0, "gateway listening");

    SendClient client;
    TEST_ASSERT(client.connect("127.0.0.1", gw.listenPort()), "client connected");

    // Real ingress session id (read back through the registry attachment surface; only this one connection)
    gateway::SessionID sid = 0;
    for (int i = 0; i < 100 && sid == 0; ++i) {
        for (gateway::SessionID s = 1; s <= 16; ++s) {
            if (gw.findClientEndpoint(s).has_value()) {
                sid = s;
                break;
            }
        }
        if (sid == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    TEST_ASSERT(sid != 0, "client session registered");
    TEST_ASSERT(gw.authenticateSession(sid, 42, "ticket"), "session authenticated");

    // Client world frame -> link frame -> ingress -> dispatch (World family) -> M1 egress -> cell
    apollo::protocol::CellCreateEntity create;
    create.entityId = 777;
    create.entityType = static_cast<apollo::protocol::EntityType>(3);
    create.spaceId = 1;
    create.position = apollo::protocol::Position(1.5f, 2.5f, 3.5f);
    const auto packet = apollo::protocol::MessageCodec::encode(create, sid);
    client.sendAll(frame_bytes(1, 0, packet));

    // Full-chain convergence: WorldApp accepts and executes -> 929 round-trip -> egress correlation reclamation
    auto* egress = gw.messageRouter() ? gw.messageRouter()->egress() : nullptr;
    TEST_ASSERT(egress != nullptr, "egress wired");
    bool converged = false;
    for (int i = 0; i < 500; ++i) {
        if (worldApp.m1Link().receivedIntents() == 1 && egress->ackedIntents() == 1) {
            converged = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    TEST_ASSERT(converged, "intent executed and ack resolved");

    TEST_ASSERT(worldApp.m1Link().rejectedFrames() == 0, "no rejections");
    TEST_ASSERT(egress->sentIntents() == 1, "one sent");
    TEST_ASSERT(egress->failedAcks() == 0, "no failed acks");
    TEST_ASSERT(egress->timedOutIntents() == 0, "no timeouts");

    client.close();
    gw.stop();
    cell.stop();
    worldApp.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

} // namespace

// ---------- 932 envelope trace propagation (P3-3 semantic-layer batch) ----------

bool test_egress_wrapped_trace() {
    std::cout << "Running: test_egress_wrapped_trace..." << std::endl;

    // span collector (sampling-hit surface; rate=1 is guaranteed by main's setenv so all spans are sampled)
    std::mutex span_mutex;
    std::vector<trace::SpanRecord> spans;
    trace::set_span_sink([&](const trace::SpanRecord& record) {
        std::lock_guard<std::mutex> lock(span_mutex);
        spans.push_back(record);
    });

    FakeCell cell;
    TEST_ASSERT(cell.healthy(), "fake cell assembled");

    M1EgressConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = cell.listen_port();
    cfg.route_json = kRouteJson;
    auto egress = makeM1Egress(cfg);
    TEST_ASSERT(egress->start(), "egress started");

    const auto frames = five_family_frames();
    TEST_ASSERT(egress->forwardIntent(77, frames[0]), "create frame accepted");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 1; }, 5000),
                "wrapped intent reached fake cell");

    const auto records = cell.records();
    TEST_ASSERT(records.size() == 1, "one recorded");
    TEST_ASSERT(records[0].wrapped, "arrived as internal envelope");
    TEST_ASSERT(records[0].contract_id == id_of(MsgId::cell_create_entity), "inner family id");
    TEST_ASSERT(records[0].request_id == 1, "request_id关联不变");
    TEST_ASSERT(records[0].session_id == 77, "session passthrough");
    TEST_ASSERT(records[0].trace.has_trace(), "trace id carried");
    TEST_ASSERT(records[0].trace.sampled, "sampled flag propagated (rate=1)");

    // gateway span (root, emitted on a sampling hit): span_id = envelope parent bits (sender
// id), parent all zeros, ordered timing from accept to emit
    std::vector<trace::SpanRecord> snapshot;
    {
        std::lock_guard<std::mutex> lock(span_mutex);
        snapshot = spans;
    }
    bool gw_span = false;
    for (const auto& s : snapshot) {
        if (s.name == "gateway_intent_forward") {
            gw_span = true;
            TEST_ASSERT(s.span_id == records[0].trace.parent_span_id,
                        "gateway span id is envelope parent");
            bool parent_zero = true;
            for (std::uint8_t b : s.ctx.parent_span_id) {
                parent_zero = parent_zero && b == 0;
            }
            TEST_ASSERT(parent_zero, "gateway span is root");
            TEST_ASSERT(s.start_ms <= s.end_ms, "span timing ordered");
        }
    }
    TEST_ASSERT(gw_span, "gateway span emitted");

    trace::set_span_sink(nullptr);
    egress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Route invalidation (cache-invalidation batch - L122 slice): a World 2001 "simulation not hosted" reply
// triggers the setRouteInvalidate callback; success (0) and backpressure (2101) do not invalidate.
bool test_egress_route_invalidate_on_not_hosted() {
    std::cout << "Running: test_egress_route_invalidate_on_not_hosted..." << std::endl;

    FakeCell cell;
    TEST_ASSERT(cell.healthy(), "fake cell assembled");

    M1EgressConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = cell.listen_port();
    cfg.route_json = kRouteJson;
    // This case covers only the invalidation callback surface, not retries - retries are disabled to keep the assertion of "one 2001 = one invalidation"
// (retry-batch 2001 semantics are covered by test_egress_transparent_retry_once).
    cfg.intent_retry_enabled = false;
    auto egress = makeM1Egress(cfg);
    TEST_ASSERT(egress->start(), "egress started");

    std::vector<std::uint64_t> invalidated;
    egress->setRouteInvalidate(
        [&invalidated](std::uint64_t session_id) { invalidated.push_back(session_id); });

    const auto frames = five_family_frames();

    // 1. Success (code 0): no invalidation
    TEST_ASSERT(egress->forwardIntent(77, frames[0]), "first accepted");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 1; }, 5000),
                "first delivered");
    TEST_ASSERT(cell.ack(cell.records().at(0).request_id, 0), "ack ok sent");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return egress->ackedIntents() == 1; }, 5000),
                "ack ok observed");
    TEST_ASSERT(invalidated.empty(), "code 0 does not invalidate route");

    // 2. Backpressure (2101): non-route cause, no invalidation
    TEST_ASSERT(egress->forwardIntent(77, frames[1]), "second accepted");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 2; }, 5000),
                "second delivered");
    TEST_ASSERT(cell.ack(cell.records().at(1).request_id, 2101), "ack backpressure sent");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return egress->failedAcks() == 1; }, 5000),
                "backpressure observed");
    TEST_ASSERT(invalidated.empty(), "backpressure does not invalidate route");

    // 3. Route-type rejection (2001 not hosted): invalidate the session route
    TEST_ASSERT(egress->forwardIntent(77, frames[2]), "third accepted");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 3; }, 5000),
                "third delivered");
    TEST_ASSERT(cell.ack(cell.records().at(2).request_id, 2001), "ack not hosted sent");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return !invalidated.empty(); }, 5000),
                "route invalidate observed");
    TEST_ASSERT(invalidated.size() == 1 && invalidated[0] == 77,
                "route invalidated for the not-hosted session");
    TEST_ASSERT(egress->failedAcks() == 2, "both rejections counted");

    egress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Transparently retry a rejected intent once (final L122 batch - user ruled "one transparent retry inside the gateway"): a World
// 2001 "simulation not hosted" makes the gateway resend the same intent once after a delay inside the link (new
// request_id, same routing hint, no client-visible surface); retry success = close out; another 2001 on the retry =
// terminal failure with no further attempts.
bool test_egress_transparent_retry_once() {
    std::cout << "Running: test_egress_transparent_retry_once..." << std::endl;

    FakeCell cell;
    TEST_ASSERT(cell.healthy(), "fake cell assembled");

    M1EgressConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = cell.listen_port();
    cfg.route_json = kRouteJson;
    cfg.intent_retry_delay_ms = 30;  // Fast test tick (production default 500 ms)
    auto egress = makeM1Egress(cfg);
    TEST_ASSERT(egress->start(), "egress started");

    std::vector<std::uint64_t> invalidated;
    egress->setRouteInvalidate(
        [&invalidated](std::uint64_t session_id) { invalidated.push_back(session_id); });

    const auto frames = five_family_frames();

    // 1. First 2001 -> invalidation callback + transparent retry arrival (same fields, new request_id, still a 932 envelope)
    TEST_ASSERT(egress->forwardIntent(77, frames[0]), "first accepted");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 1; }, 5000),
                "first delivered");
    TEST_ASSERT(egress->sentIntents() == 1, "one sent before rejection");
    TEST_ASSERT(egress->retriedIntents() == 0, "no retry before rejection");
    TEST_ASSERT(cell.ack(cell.records().at(0).request_id, 2001), "ack not hosted sent");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return !invalidated.empty(); }, 5000),
                "route invalidated on first 2001");

    // Retry deadline -> the same intent is resent (cell receives a second record)
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 2; }, 5000),
                "transparent retry delivered");
    TEST_ASSERT(egress->retriedIntents() == 1, "one retry issued");
    TEST_ASSERT(egress->sentIntents() == 2, "two sends total");
    const auto retry_record = cell.records().at(1);
    TEST_ASSERT(retry_record.contract_id == id_of(MsgId::cell_create_entity),
                "retry same family");
    TEST_ASSERT(retry_record.session_id == 77, "retry same session");
    TEST_ASSERT(retry_record.request_id != cell.records().at(0).request_id,
                "retry fresh request_id");
    TEST_ASSERT(retry_record.wrapped, "retry still 932 envelope");
    TEST_ASSERT(retry_record.trace.has_trace(), "retry carries trace");
    // Field mirror matches the first send item by item (entityId/entityType/spaceId/position)
    const auto first = cell.records().at(0).fields;
    const auto second = retry_record.fields;
    TEST_ASSERT(first.size() == second.size(), "same field count");
    for (std::size_t i = 2; i < first.size(); ++i) {
        TEST_ASSERT(first[i].integer == second[i].integer &&
                        first[i].real == second[i].real,
                    "retry field mirror");
    }

    // Successful retry reply (code 0) -> close out (retried does not retry again, failed=1 for the original rejection)
    TEST_ASSERT(cell.ack(retry_record.request_id, 0), "retry ack ok sent");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return egress->ackedIntents() == 1; }, 5000),
                "retry acked");
    TEST_ASSERT(egress->failedAcks() == 1, "first 2001 counted as raw rejection");
    TEST_ASSERT(egress->timedOutIntents() == 0, "no timeout");
    TEST_ASSERT(egress->pendingAcks() == 0, "pending drained");

    // 2. First 2001 plus 2001 on retry = terminal failure (no third send)
    TEST_ASSERT(egress->forwardIntent(77, frames[1]), "second intent accepted");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 3; }, 5000),
                "second intent delivered");
    TEST_ASSERT(cell.ack(cell.records().at(2).request_id, 2001), "second not hosted ack");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 4; }, 5000),
                "second intent retried");
    TEST_ASSERT(egress->retriedIntents() == 2, "two retries issued");
    TEST_ASSERT(cell.ack(cell.records().at(3).request_id, 2001), "retry again not hosted");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return egress->pendingAcks() == 0; }, 5000),
                "retry rejection settles");
    TEST_ASSERT(egress->failedAcks() == 3, "three raw rejections (2001 pairs)");
    TEST_ASSERT(egress->retriedIntents() == 2, "no third retry");
    TEST_ASSERT(egress->sentIntents() == 4, "four sends total (two intents × two attempts)");
    TEST_ASSERT(cell.count() == 4, "exactly two deliveries for second intent");
    // The terminal 2001 also triggers the invalidation callback (harmless - the next intent re-resolves routes as usual), three times in total
    TEST_ASSERT(invalidated.size() == 3, "invalidate fired for every 2001 round");

    egress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// D08 #4 redirection limit (final L122 batch): after consecutive 2001 replies for the same route identity (space/cell/direct-endpoint 4-tuple)
// reach the cap, stop transparent retries - each 2001 still invalidates the session route cache (the host falls back
// to a directory lookup and re-resolves) but no longer burns the retry budget; if the host re-resolves to a different
// route (hint changed) or receives code 0 proving the route is usable, the budget resets.
bool test_egress_redirect_limit_resets_on_route_change() {
    std::cout << "Running: test_egress_redirect_limit_resets_on_route_change..." << std::endl;

    FakeCell cell;
    TEST_ASSERT(cell.healthy(), "fake cell assembled");

    M1EgressConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = cell.listen_port();
    cfg.route_json = kRouteJson;
    cfg.intent_retry_delay_ms = 30;       // Fast test tick (production default 500 ms)
    cfg.max_redirects_per_route = 2;      // Stop retrying after two 2001 replies on the same route
    auto egress = makeM1Egress(cfg);
    TEST_ASSERT(egress->start(), "egress started");

    std::vector<std::uint64_t> invalidated;
    egress->setRouteInvalidate(
        [&invalidated](std::uint64_t session_id) { invalidated.push_back(session_id); });

    const auto frames = five_family_frames();
    const auto records = [&cell] { return cell.records(); };

    // 1. Route A (space=7/cell=3), intent 1: first 2001 plus retry 2001 = two redirections
// (rejects=2, budget exhausted; the retry reply itself also counts toward consecutive 2001s).
    TEST_ASSERT(egress->forwardIntent(77, frames[0], 7, 3), "intent 1 accepted");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 1; }, 5000),
                "intent 1 delivered");
    TEST_ASSERT(cell.ack(records().at(0).request_id, 2001), "intent 1 first 2001");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 2; }, 5000),
                "intent 1 retried");
    TEST_ASSERT(egress->retriedIntents() == 1, "intent 1 one retry within budget");
    TEST_ASSERT(cell.ack(records().at(1).request_id, 2001), "intent 1 retry 2001");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return egress->pendingAcks() == 0; }, 5000),
                "intent 1 settles");
    TEST_ASSERT(egress->redirectLimitHits() == 0, "budget not exhausted yet");

    // 2. Intent 2 on the same route: the third 2001 exceeds the limit - stop retrying, but still invalidate the cache (directory fallback surface).
    TEST_ASSERT(egress->forwardIntent(77, frames[1], 7, 3), "intent 2 accepted");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 3; }, 5000),
                "intent 2 delivered");
    TEST_ASSERT(cell.ack(records().at(2).request_id, 2001), "intent 2 2001");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return egress->redirectLimitHits() == 1; }, 5000),
                "redirect limit hit on intent 2");
    TEST_ASSERT(egress->retriedIntents() == 1, "intent 2 not retried (limit)");
    TEST_ASSERT(egress->pendingAcks() == 0, "intent 2 terminal");
    TEST_ASSERT(cell.count() == 3, "intent 2 exact one delivery");
    TEST_ASSERT(invalidated.size() == 3, "every 2001 still invalidates (directory fallback)");

    // 3. Intent 3 on the same route: still over the limit - no retry, cache invalidation only.
    TEST_ASSERT(egress->forwardIntent(77, frames[2], 7, 3), "intent 3 accepted");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 4; }, 5000),
                "intent 3 delivered");
    TEST_ASSERT(cell.ack(records().at(3).request_id, 2001), "intent 3 2001");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return egress->redirectLimitHits() == 2; }, 5000),
                "redirect limit hit again on intent 3");
    TEST_ASSERT(egress->retriedIntents() == 1, "intent 3 still not retried");
    TEST_ASSERT(cell.count() == 4, "intent 3 exact one delivery");
    TEST_ASSERT(invalidated.size() == 4, "intent 3 invalidation fired");

    // 4. Host switches routes (space=8/cell=4, simulating a new projection after directory re-resolution): budget resets, retries resume.
    TEST_ASSERT(egress->forwardIntent(77, frames[3], 8, 4), "intent 4 accepted");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 5; }, 5000),
                "intent 4 delivered");
    TEST_ASSERT(cell.ack(records().at(4).request_id, 2001), "intent 4 2001");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 6; }, 5000),
                "intent 4 retried after route change");
    TEST_ASSERT(egress->retriedIntents() == 2, "new route restores retry budget");
    TEST_ASSERT(cell.ack(records().at(5).request_id, 2001), "intent 4 retry 2001");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return egress->pendingAcks() == 0; }, 5000),
                "intent 4 settles");
    TEST_ASSERT(egress->redirectLimitHits() == 2, "new route did not trip limit");

    // 5. Code 0 on the same route = proof the route is usable: limit ledger cleared.
    TEST_ASSERT(egress->forwardIntent(77, frames[4], 8, 4), "intent 5 accepted");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 7; }, 5000),
                "intent 5 delivered");
    TEST_ASSERT(cell.ack(records().at(6).request_id, 0), "intent 5 ack ok");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return egress->ackedIntents() == 1; }, 5000),
                "intent 5 acked");

    // 6. Another 2001 on the same route: the ledger was cleared, so this is the first count (1 <= 2) and retries resume (without clearing it would be 3 > 2 and blocked).
    TEST_ASSERT(egress->forwardIntent(77, frames[0], 8, 4), "intent 6 accepted");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 8; }, 5000),
                "intent 6 delivered");
    TEST_ASSERT(cell.ack(records().at(7).request_id, 2001), "intent 6 2001");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 9; }, 5000),
                "intent 6 retried after ack-0 reset");
    TEST_ASSERT(egress->retriedIntents() == 3, "ack-0 reset restores retry budget");
    TEST_ASSERT(cell.ack(records().at(8).request_id, 2001), "intent 6 retry 2001");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return egress->pendingAcks() == 0; }, 5000),
                "intent 6 settles");
    TEST_ASSERT(egress->redirectLimitHits() == 2, "ack-0 reset did not trip limit");

    TEST_ASSERT(egress->failedAcks() == 8, "eight raw 2001 rejections");
    TEST_ASSERT(egress->sentIntents() == 9, "nine sends total");
    TEST_ASSERT(invalidated.size() == 8, "invalidate fired for every 2001 round");

    egress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// L122 gateway-to-cell direct link: intents carrying an owning-cell endpoint are delivered directly to that cell's M1 surface
// (no physical relay through the World management endpoint); 929 replies and 939 client downlink traffic flow back over the same direct link,
// and items wait in the mailbox for the next tick when their endpoint is not ready (per-item readiness gate: no drops, no blocking of other endpoints).
bool test_egress_direct_cell_dial() {
    std::cout << "Running: test_egress_direct_cell_dial..." << std::endl;

    FakeCell cell;  // Owning cell's M1 receiver (self_name=world, passive gateway endpoint)
    TEST_ASSERT(cell.healthy(), "cell assembled");
    const auto cell_port = cell.listen_port();

    M1EgressConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 1;  // Unreachable World port: the direct path does not depend on the World relay link
    cfg.route_json = kRouteJson;
    auto egress = makeM1Egress(cfg);
    TEST_ASSERT(egress->start(), "egress started");
    TEST_ASSERT(!egress->worldConnected(), "world relay link stays down");

    // Client frame (939 downlink payload)
    apollo::protocol::CellEntityMove move;
    move.entityId = 7;
    move.oldPos = apollo::protocol::Position(1.0f, 1.0f, 1.0f);
    move.newPos = apollo::protocol::Position(2.0f, 2.0f, 2.0f);
    const auto downlink = apollo::protocol::MessageCodec::encode(move, 77);
    std::vector<std::uint8_t> delivered;
    egress->setClientDeliver([&delivered](std::uint64_t, std::uint32_t,
                                          const std::vector<std::uint8_t>& payload) {
        delivered = payload;
    });

    const auto frames = five_family_frames();
    TEST_ASSERT(egress->forwardIntent(77, frames[0], /*space_id=*/7, /*cell_id=*/3,
                                      "127.0.0.1", cell_port),
                "direct intent accepted");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return cell.count() == 1; }, 5000),
                "direct intent reached owning cell");
    TEST_ASSERT(egress->directCellIntents() == 1, "direct cell intent counted");
    TEST_ASSERT(egress->sentIntents() == 1, "one sent");
    TEST_ASSERT(!egress->worldConnected(), "still direct only (no relay dial)");

    const auto rec = cell.records().at(0);
    TEST_ASSERT(rec.wrapped, "direct intent still 932 envelope");
    TEST_ASSERT(rec.contract_id == id_of(MsgId::cell_create_entity), "inner family id");
    TEST_ASSERT(rec.cell_id == 3 && rec.space_id == 7,
                "direct envelope carries owning cell/space hints");

    // 929 reply flows back over the direct link -> correlation reclamation
    TEST_ASSERT(cell.ack(rec.request_id, 0), "direct ack sent");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return egress->ackedIntents() == 1; }, 5000),
                "direct ack resolved");
    TEST_ASSERT(egress->pendingAcks() == 0, "pending drained");
    TEST_ASSERT(egress->failedAcks() == 0, "no failed acks");

    // 939 client downlink flows back over the direct link -> delivered to the egress
    TEST_ASSERT(cell.deliver(77, 0, downlink), "direct deliver sent");
    TEST_ASSERT(pump_both(*egress, cell, [&] { return !delivered.empty(); }, 5000),
                "direct client downlink delivered");
    TEST_ASSERT(egress->deliveredClients() == 1, "one downlink delivered");
    TEST_ASSERT(delivered == downlink, "downlink payload verbatim");

    egress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

int main() {
    std::cout << "=== Apollo Gateway M1 Egress Test Suite ===" << std::endl;

    // Header-sampling dev override (logging.md §5.1 APOLLO_TRACE_SAMPLE_RATE): rate=1
// samples everything - deterministic trace propagation assertions; head_sampler reads it on first use
    setenv("APOLLO_TRACE_SAMPLE_RATE", "1", 1);

    int failed = 0;
    if (!test_egress_forwards_five_families()) ++failed;
    if (!test_egress_timeout_sweep()) ++failed;
    if (!test_egress_restart_does_not_replay_ambiguous_requests()) ++failed;
    if (!test_egress_unforwardable_frames()) ++failed;
    if (!test_egress_corrupt_body_frame()) ++failed;
    if (!test_egress_inbox_overflow()) ++failed;
    if (!test_egress_route_table_missing()) ++failed;
    if (!test_egress_wrapped_trace()) ++failed;
    if (!test_egress_route_invalidate_on_not_hosted()) ++failed;
    if (!test_egress_transparent_retry_once()) ++failed;
    if (!test_egress_redirect_limit_resets_on_route_change()) ++failed;
    if (!test_egress_direct_cell_dial()) ++failed;
    if (!test_gateway_cell_e2e()) ++failed;

    if (failed == 0) {
        std::cout << "ALL GATEWAY M1 EGRESS TESTS PASSED" << std::endl;
        return 0;
    }
    std::cout << failed << " GATEWAY M1 EGRESS TESTS FAILED" << std::endl;
    return 1;
}

#else // _WIN32

// The link TCP base is not part of the M1 batch (POSIX only) - the test body is a no-op on Windows
int main() {
    std::cout << "=== Apollo Gateway M1 Egress Test Suite (windows no-op) ===" << std::endl;
    return 0;
}

#endif // !_WIN32
