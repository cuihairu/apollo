// Squad acceptance-reroute relay unit test (04 §4.3 acceptance-reroute
// batch): the World M1 link server's squad relay face on the real wire —
// 972 dialing-in from a cell relays to the configured Base peer; 973/976
// from the configured Base peer route back to the requesting cell by
// request_id association. Dormant relay (empty peer), forged sender (a peer
// whose self-reported name is not the configured Base), and unknown request
// association are counted drops, never routed.
//
// Assembly: makeM1LinkServer directly (no WorldApp stack — this face is the
// link server's own) + one LinkManager active endpoint per simulated peer;
// the test thread pumps everything (zero internal threads, the same seam
// discipline as the production hosts).

#include "world_app/m1_link_server.hpp"
#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/link/route_table.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"

#include <chrono>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {
namespace link = apollo::net::link;
namespace wire = apollo::net::wire;
using apollo::contract::gen::MsgId;

void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

void stage(const char* name) { std::cout << "  .. " << name << std::endl; }

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

constexpr std::uint16_t id_of(MsgId id) { return static_cast<std::uint16_t>(id); }
constexpr std::uint16_t kValidationRequestId = id_of(MsgId::squad_validation_request);
constexpr std::uint16_t kValidationReplyId = id_of(MsgId::squad_validation_reply);
constexpr std::uint16_t kCredentialBundleId = id_of(MsgId::squad_credential_bundle);

// Simulated dialing-in peer: a LinkManager active endpoint with the squad
// bare frames' dispatch handlers recording every inbound payload (decode at
// assert time, mirroring the production acceptors' field-count guards).
class RawPeer {
public:
    RawPeer(const std::string& self_name, const std::string& host,
            std::uint16_t port, const std::string& route_json) {
        if (!load_route_table(route_json)) {
            throw std::runtime_error("route table load failed");
        }
        link::LinkManagerConfig mc;
        mc.self_name = self_name;
        mc.route_version = link::route_version_from_hash(table_.schema_hash());
        manager_ = std::make_unique<link::LinkManager>(mc);
        link::EndpointConfig ep;
        ep.name = "world";
        ep.host = host;
        ep.port = port;
        ep.role = link::EndpointRole::kActive;
        if (!manager_->add_endpoint(ep)) {
            throw std::runtime_error("peer endpoint add failed");
        }
        // The active endpoint's link object exists as soon as add_endpoint
        // runs (reconnects reuse it) — one-time dispatch assembly.
        auto& dispatcher = manager_->link("world")->dispatcher();
        dispatcher.set_route_table(&table_);
        dispatcher.allow_domain("internal");
        for (const std::uint16_t id :
             {kValidationRequestId, kValidationReplyId, kCredentialBundleId}) {
            dispatcher.set_handler(
                id, [this, id](std::uint16_t, const std::uint8_t* data, std::size_t size) {
                    received_[id].push_back(
                        std::vector<std::uint8_t>(data, data + size));
                });
        }
    }

    void pump(std::uint64_t now) { manager_->pump(now); }

    bool up() const {
        auto* l = manager_->link("world");
        return l != nullptr && l->state() == link::LinkState::kUp;
    }

    bool send(std::uint16_t msg_id, std::vector<wire::FieldValue> fields) {
        auto* l = manager_->link("world");
        if (l == nullptr || l->state() != link::LinkState::kUp) return false;
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(msg_id, fields, payload)) return false;
        return l->send(msg_id, payload.data(), payload.size(),
                       link::SendClass::kReliable) == link::SendCode::kAccepted;
    }

    // Inbound payloads of one frame type since the last take (move-out).
    std::vector<std::vector<std::uint8_t>> take(std::uint16_t msg_id) {
        auto out = std::move(received_[msg_id]);
        received_[msg_id].clear();
        return out;
    }

    // Non-consuming arrival count (poll predicates use this — take() moves
    // out, so a predicate must never take).
    std::size_t count(std::uint16_t msg_id) const {
        const auto it = received_.find(msg_id);
        return it == received_.end() ? 0 : it->second.size();
    }

private:
    bool load_route_table(const std::string& route_json) {
        std::ifstream in(route_json, std::ios::binary);
        if (!in) return false;
        std::ostringstream buffer;
        buffer << in.rdbuf();
#if APOLLO_NET_LINK_HAS_JSON
        return link::load_route_table_json(buffer.str(), table_);
#else
        (void)route_json;
        return false;
#endif
    }

    link::RouteTable table_;
    std::unique_ptr<link::LinkManager> manager_;
    std::unordered_map<std::uint16_t, std::vector<std::vector<std::uint8_t>>> received_;
};

// pump_until: one beat for the server and every simulated peer, then poll.
template <typename Pred>
void pump_until(world_app::M1LinkServer& server,
                std::vector<RawPeer*>& peers, Pred&& done, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms);
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) {
            throw std::runtime_error("pump_until deadline exceeded");
        }
        const auto now = now_ms();
        server.pump(now);
        for (auto* peer : peers) peer->pump(now);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

wire::FieldValue int_field(std::int64_t value) {
    wire::FieldValue field;
    field.integer = value;
    return field;
}

wire::FieldValue text_field(std::string value) {
    wire::FieldValue field;
    field.text = std::move(value);
    return field;
}

// Decode-at-assert helper: every received payload must decode to the exact
// field count of its contract message (a truncated relay never passes).
std::vector<wire::FieldValue> decode(std::uint16_t msg_id,
                                     const std::vector<std::uint8_t>& payload,
                                     std::size_t field_count) {
    std::vector<wire::FieldValue> fields;
    require(wire::decode_payload(msg_id, payload.data(), payload.size(), fields) &&
                fields.size() == field_count,
            "relay frame decode/field count mismatch");
    return fields;
}

void squad_relay_roundtrip(const std::string& route_json) {
    stage("roundtrip: assembly");
    world_app::M1LinkConfig config;
    config.host = "127.0.0.1";
    config.port = 0;  // kernel-assigned: test reads back via listenPort()
    config.route_json = route_json;
    config.squad_base_peer = "base-squad-1";
    auto server = world_app::makeM1LinkServer(
        config, [](const world_app::IntentEnvelope&) {});
    require(server->start(), "relay server did not start");
    const auto port = server->listenPort();
    require(port != 0, "relay server did not listen");

    RawPeer cell("cell-31", "127.0.0.1", port, route_json);
    RawPeer base("base-squad-1", "127.0.0.1", port, route_json);
    std::vector<RawPeer*> peers{&cell, &base};
    pump_until(*server, peers, [&] { return cell.up() && base.up(); }, 5000);

    // ---- 972 from the cell relays to the configured Base peer ----
    stage("roundtrip: 972 forward");
    require(cell.send(kValidationRequestId,
                      {int_field(7), int_field(5), int_field(9), int_field(31),
                       text_field("100,101")}),
            "cell 972 send refused");
    pump_until(*server, peers, [&] { return base.count(kValidationRequestId) > 0; },
               5000);
    {
        const auto fields = decode(kValidationRequestId,
                                   base.take(kValidationRequestId).front(), 5);
        require(fields[0].integer == 7 && fields[1].integer == 5 &&
                    fields[2].integer == 9 && fields[3].integer == 31 &&
                    fields[4].text == "100,101",
                "relayed 972 fields distorted");
    }
    require(server->squadRelayValidationsIn() == 1, "972 intake not counted");
    require(server->squadRelayDrops() == 0, "happy path produced drops");

    // ---- 973 from the configured Base routes back to the requesting cell ----
    stage("roundtrip: 973 route-back");
    require(base.send(kValidationReplyId,
                      {int_field(7), int_field(1), text_field("hash-7"),
                       text_field(""), int_field(0)}),
            "base 973 send refused");
    pump_until(*server, peers, [&] { return cell.count(kValidationReplyId) > 0; },
               5000);
    {
        const auto fields = decode(kValidationReplyId,
                                   cell.take(kValidationReplyId).front(), 5);
        require(fields[0].integer == 7 && fields[1].integer == 1 &&
                    fields[2].text == "hash-7" && fields[4].integer == 0,
                "routed-back 973 fields distorted");
    }
    require(server->squadRelayRepliesIn() == 1, "973 intake not counted");

    // ---- 976 from the configured Base routes back the same way ----
    stage("roundtrip: 976 route-back");
    require(base.send(kCredentialBundleId,
                      {int_field(7), int_field(3), int_field(11), int_field(100),
                       int_field(5), int_field(9), int_field(31),
                       text_field("hash-7"), int_field(1000), int_field(2000),
                       text_field("base:1")}),
            "base 976 send refused");
    pump_until(*server, peers, [&] { return cell.count(kCredentialBundleId) > 0; },
               5000);
    {
        const auto fields = decode(kCredentialBundleId,
                                   cell.take(kCredentialBundleId).front(), 11);
        require(fields[0].integer == 7 && fields[1].integer == 3 &&
                    fields[2].integer == 11 && fields[3].integer == 100 &&
                    fields[6].integer == 31 && fields[7].text == "hash-7" &&
                    fields[10].text == "base:1",
                "routed-back 976 fields distorted");
    }
    require(server->squadRelayCredentialsIn() == 1, "976 intake not counted");
    require(server->squadRelayDrops() == 0, "roundtrip left drops behind");

    // ---- A second 972 opens its own association (the ledger holds more
    // than one pending request) ----
    stage("roundtrip: second 972");
    require(cell.send(kValidationRequestId,
                      {int_field(8), int_field(6), int_field(9), int_field(31),
                       text_field("103")}),
            "cell second 972 send refused");
    pump_until(*server, peers, [&] { return base.count(kValidationRequestId) > 0; },
               5000);
    {
        const auto fields = decode(kValidationRequestId,
                                   base.take(kValidationRequestId).front(), 5);
        require(fields[0].integer == 8 && fields[4].text == "103",
                "second 972 association distorted");
    }
    require(server->squadRelayValidationsIn() == 2, "second 972 not counted");
    require(server->squadRelayDrops() == 0, "second 972 produced drops");

    server->stop();
}

void squad_relay_dormant(const std::string& route_json) {
    // Empty squad_base_peer = relay face dormant: 972 intake counted, never
    // forwarded (the count drops).
    world_app::M1LinkConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.route_json = route_json;
    config.squad_base_peer.clear();
    auto server = world_app::makeM1LinkServer(
        config, [](const world_app::IntentEnvelope&) {});
    require(server->start(), "dormant server did not start");
    const auto port = server->listenPort();

    RawPeer cell("cell-31", "127.0.0.1", port, route_json);
    std::vector<RawPeer*> peers{&cell};
    pump_until(*server, peers, [&] { return cell.up(); }, 5000);
    require(cell.send(kValidationRequestId,
                      {int_field(9), int_field(5), int_field(9), int_field(31),
                       text_field("100")}),
            "cell 972 send refused");
    // Let the server pump swallow the frame (no peer would receive it even
    // if misrouted — none is connected).
    pump_until(*server, peers, [&] { return server->squadRelayValidationsIn() == 1; },
               5000);
    require(server->squadRelayDrops() == 1, "dormant 972 not counted as drop");
    server->stop();
}

void squad_relay_forged_and_unknown(const std::string& route_json) {
    world_app::M1LinkConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.route_json = route_json;
    config.squad_base_peer = "base-squad-1";
    auto server = world_app::makeM1LinkServer(
        config, [](const world_app::IntentEnvelope&) {});
    require(server->start(), "server did not start");
    const auto port = server->listenPort();

    RawPeer cell("cell-31", "127.0.0.1", port, route_json);
    RawPeer base("base-squad-1", "127.0.0.1", port, route_json);
    RawPeer impostor("base-impostor", "127.0.0.1", port, route_json);
    std::vector<RawPeer*> peers{&cell, &base, &impostor};
    pump_until(*server, peers, [&] { return cell.up() && base.up() && impostor.up(); },
               5000);

    // Open a real association so the negatives below cannot pass by accident.
    require(cell.send(kValidationRequestId,
                      {int_field(7), int_field(5), int_field(9), int_field(31),
                       text_field("100")}),
            "cell 972 send refused");
    pump_until(*server, peers, [&] { return base.count(kValidationRequestId) > 0; },
               5000);
    require(server->squadRelayDrops() == 0, "association setup produced drops");
    cell.take(kValidationReplyId);
    cell.take(kCredentialBundleId);

    // ---- 973 from a non-configured peer = forged sender, counted drop ----
    require(impostor.send(kValidationReplyId,
                          {int_field(7), int_field(1), text_field("forged"),
                           text_field(""), int_field(0)}),
            "impostor 973 send refused");
    pump_until(*server, peers, [&] { return server->squadRelayDrops() == 1; }, 5000);
    require(cell.take(kValidationReplyId).empty(), "forged 973 reached the cell");
    require(server->squadRelayRepliesIn() == 0, "forged 973 counted as intake");

    // ---- 976 from a non-configured peer = same gate ----
    require(impostor.send(kCredentialBundleId,
                          {int_field(7), int_field(3), int_field(11), int_field(100),
                           int_field(5), int_field(9), int_field(31),
                           text_field("forged"), int_field(1000), int_field(2000),
                           text_field("base:9")}),
            "impostor 976 send refused");
    pump_until(*server, peers, [&] { return server->squadRelayDrops() == 2; }, 5000);
    require(cell.take(kCredentialBundleId).empty(), "forged 976 reached the cell");
    require(server->squadRelayCredentialsIn() == 0, "forged 976 counted as intake");

    // ---- Unknown request association = counted drop even from the real
    // Base (the frame is genuine intake from the configured sender — only
    // forged senders stay out of the intake counters) ----
    require(base.send(kValidationReplyId,
                      {int_field(999), int_field(1), text_field("hash"),
                       text_field(""), int_field(0)}),
            "base unknown-id 973 send refused");
    pump_until(*server, peers, [&] { return server->squadRelayDrops() == 3; }, 5000);
    require(cell.take(kValidationReplyId).empty(),
            "unknown-association 973 reached the cell");
    require(server->squadRelayRepliesIn() == 1,
            "real-base unknown-association 973 not counted as intake");

    // ---- The real association still works after the negatives ----
    require(base.send(kValidationReplyId,
                      {int_field(7), int_field(1), text_field("hash-7"),
                       text_field(""), int_field(0)}),
            "base 973 send refused");
    pump_until(*server, peers, [&] { return cell.count(kValidationReplyId) > 0; },
               5000);
    require(server->squadRelayRepliesIn() == 2, "post-negative 973 not counted");

    server->stop();
}

} // namespace

int main() {
#if defined(_WIN32)
    std::cout << "SKIP: squad relay test requires POSIX TCP\n";
    return 0;
#else
    const char* route_json = APOLLO_TEST_ROUTE_JSON;
    try {
        squad_relay_roundtrip(route_json);
        squad_relay_dormant(route_json);
        squad_relay_forged_and_unknown(route_json);
    } catch (const std::exception& ex) {
        std::cerr << "FAIL: " << ex.what() << '\n';
        return 1;
    }
    std::cout << "World squad relay passed\n";
    return 0;
#endif
}
