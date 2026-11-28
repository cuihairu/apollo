#include "gateway/gateway_control_server.hpp"

#if !defined(_WIN32)

// Gateway drain-control acceptance surface, real implementation (P4 drain
// batch): an InterServerLink passive endpoint + contract wire unpacking + a
// 955 in-place reply. The mechanism has zero internal threads — the pump is
// driven by the host (the GatewayServer pump thread), and both the on_request
// delivery and the reply happen on the host pump thread (the drain state
// machine is single-thread exclusive, lock-free).
//
// Acceptance-surface discipline: 954 raw-frame acceptance (same shape as 952
// — the control-orchestration family does not use the 932 envelope);
// request_id = 0 is reserved (a missing reply correlation key is silently
// dropped and not counted on the handler-reject face).

#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"

#include <atomic>
#include <fstream>
#include <sstream>
#include <utility>
#include <vector>

#endif // !_WIN32

namespace gateway {

#if !defined(_WIN32)

namespace {

namespace link = apollo::net::link;
namespace wire = apollo::net::wire;

using apollo::contract::gen::MsgId;

constexpr std::uint16_t id_of(MsgId id) {
    return static_cast<std::uint16_t>(id);
}

class GatewayControlServerImpl final : public GatewayControlServer {
public:
    GatewayControlServerImpl(
        GatewayControlConfig config,
        std::function<DrainStatus(const DrainControlRequest&)> on_request)
        : config_(std::move(config)), on_request_(std::move(on_request)) {}

    bool start() override {
        if (started_.load(std::memory_order_acquire)) {
            return true;
        }
        route_table_ = std::make_unique<link::RouteTable>();
        if (config_.route_json.empty()) {
            return false;  // surface assembly errors (empty path = refuse to start, no implicit fallback)
        }
        std::ifstream in(config_.route_json, std::ios::binary);
        if (!in) {
            return false;
        }
        std::ostringstream buffer;
        buffer << in.rdbuf();
#if APOLLO_NET_LINK_HAS_JSON
        if (!link::load_route_table_json(buffer.str(), *route_table_)) {
            return false;
        }
#else
        return false;
#endif

        link::LinkManagerConfig mc;
        mc.self_name = config_.self_name;  // this process's handshake identity (distinguishes peer keys across gateways)
        mc.route_version = link::route_version_from_hash(route_table_->schema_hash());
        mc.compat_route_versions = link::compat_route_versions_from_env();
        manager_ = std::make_unique<link::LinkManager>(mc);

        link::EndpointConfig ep;
        ep.name = "ops";  // endpoint slot name (passive-face links are keyed by the dialer's self_name)
        ep.host = config_.host;
        ep.port = config_.port;
        ep.role = link::EndpointRole::kPassive;
        if (!manager_->add_endpoint(ep)) {
            manager_.reset();
            route_table_.reset();
            return false;
        }

        // handler / table / whitelist are assembled as a new peer comes up
        // (the link object is address-stable after the peer_listener
        // callback; a reconnect = a new link of the same name re-passing
        // through this assembly).
        manager_->set_peer_listener([this](link::InterServerLink& peer) {
            install_dispatching(peer);
        });

        started_.store(true, std::memory_order_release);
        return true;
    }

    void stop() override {
        started_.store(false, std::memory_order_release);
        manager_.reset();  // listener and links close with the manager's destruction
    }

    void pump(std::uint64_t now_ms) override {
        if (manager_) {
            manager_->pump(now_ms);
        }
    }

    std::uint16_t listenPort() const override {
        return manager_ ? manager_->endpoint_port("ops") : 0;
    }

private:
    void install_dispatching(link::InterServerLink& peer) {
        auto& dispatcher = peer.dispatcher();
        dispatcher.set_route_table(route_table_.get());
        dispatcher.allow_domain("internal");  // §11.3 uplink whitelist: the control-orchestration family passes the gate
        // 954 raw-frame acceptance + 955 in-place reply (executed
        // synchronously at the acceptance point — the drain state machine
        // belongs to the host pump thread; the snapshot is queried and
        // answered immediately, with no deferred surface).
        dispatcher.set_handler(
            id_of(MsgId::gateway_drain_request),
            [&peer, this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
                handle_request_frame(peer, data, size);
            });
    }

    void handle_request_frame(link::InterServerLink& peer, const std::uint8_t* data,
                              std::size_t size) {
        std::vector<wire::FieldValue> fields;
        if (!wire::decode_payload(id_of(MsgId::gateway_drain_request), data, size, fields)
            || fields.size() != 3 || on_request_ == nullptr) {
            return;
        }
        DrainControlRequest req;
        req.request_id = static_cast<std::uint64_t>(fields[0].integer);
        req.op = static_cast<std::int32_t>(fields[1].integer);
        req.deadline_s = static_cast<std::uint64_t>(fields[2].integer);
        if (req.request_id == 0) {
            return;  // 0 is reserved (silently drop when the reply correlation key is absent)
        }
        const DrainStatus st = on_request_(req);

        std::vector<wire::FieldValue> out(6);
        out[0].integer = static_cast<std::int64_t>(req.request_id);
        out[1].integer = req.op;
        out[2].integer = st.ok ? 1 : 0;
        out[3].integer = st.state;
        out[4].integer = static_cast<std::int64_t>(st.active_connections);
        out[5].text = st.detail;
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(id_of(MsgId::gateway_drain_reply), out, payload)) {
            return;
        }
        // Reliable: control replies must not be lost; queue them while the
        // link is disconnected and deliver exactly once on reconnect.
        (void)peer.send(id_of(MsgId::gateway_drain_reply), payload.data(), payload.size(),
                        link::SendClass::kReliable);
    }

    GatewayControlConfig config_;
    std::function<DrainStatus(const DrainControlRequest&)> on_request_;
    std::unique_ptr<link::RouteTable> route_table_;
    std::unique_ptr<link::LinkManager> manager_;
    std::atomic<bool> started_{false};
};

} // namespace

std::unique_ptr<GatewayControlServer> makeGatewayControlServer(
    GatewayControlConfig config,
    std::function<DrainStatus(const DrainControlRequest&)> on_request) {
    return std::make_unique<GatewayControlServerImpl>(std::move(config),
                                                      std::move(on_request));
}

#else // _WIN32

std::unique_ptr<GatewayControlServer> makeGatewayControlServer(
    GatewayControlConfig /*config*/,
    std::function<DrainStatus(const DrainControlRequest&)> /*on_request*/) {
    // The link TCP base is not part of the M1 batch (POSIX only) — Windows
    // falls back to the null stub (start=true / pump idle / port 0, same
    // terms as the header note); the GatewayServer assembly surface has no
    // #if.
    return std::make_unique<GatewayControlServer>();
}

#endif // !_WIN32

} // namespace gateway
