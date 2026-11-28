#pragma once

// One-shot dial session between Zones (P0-2 route 2: the outbound substrate for the 933 write stop / 935
// snapshot / 937 handover). Same shape as fleetctl ControlDial: RouteTable + LinkManager active endpoint
// + RpcClient self-pump thread -- call waits synchronously on the calling thread (the rule against pumping
// on the pump thread is unchanged).
// The peer's accepting side = PlayerStoreLinkServer (passive self_name "base"; the handshake only checks
// route_version -- the dialer is entered into the peer's peer table under its reported name, and RpcServer
// wires up along the new link).
// Header-only direct-compile idiom (app-domain piece, not part of the game_session module).

#include "player_store/migration_wire.hpp"

#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/link/route_table.hpp"
#include "apollo/net/linkrpc/rpc_channel.hpp"

#include <atomic>
#include <chrono>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <thread>
#include <vector>

#if APOLLO_NET_LINK_HAS_JSON

namespace player_store {

namespace link = apollo::net::link;

class StoreDial {
public:
    // route_json = contract route table path (the same one as the accepting side -- only matching
    // route_version within the domain can handshake). self_name = the dialer's reported identity (the peer
    // enters it into the peer table).
    // peer_name = the peer's G-1 component name (zone accepting side = "base").
    StoreDial(const std::string& route_json, const std::string& self_name,
             const std::string& peer_name, const std::string& host,
             std::uint16_t port)
        : peer_name_(peer_name) {
        route_table_ = std::make_unique<link::RouteTable>();
        std::ifstream in(route_json, std::ios::binary);
        std::ostringstream buffer;
        if (!in || !link::load_route_table_json(
                       (buffer << in.rdbuf(), buffer.str()), *route_table_)) {
            route_table_.reset();
            return;  // wiring errors are made visible: ready() is false, with no implicit fallback
        }

        link::LinkManagerConfig mc;
        mc.self_name = self_name;
        mc.route_version = link::route_version_from_hash(route_table_->schema_hash());
        manager_ = std::make_unique<link::LinkManager>(mc);

        link::EndpointConfig ep;
        ep.name = peer_name;
        ep.host = host;
        ep.port = port;
        ep.role = link::EndpointRole::kActive;
        if (!manager_->add_endpoint(ep)) {
            manager_.reset();
            route_table_.reset();
            return;
        }

        auto* peer = manager_->link(ep.name);
        peer->dispatcher().set_route_table(route_table_.get());
        peer->dispatcher().allow_domain("internal");  // admit the RPC envelope family
        client_ = std::make_unique<apollo::net::linkrpc::RpcClient>(*peer);

        running_ = true;
        pump_ = std::thread([this]() {
            while (running_.load(std::memory_order_acquire)) {
                manager_->pump(now_ms());
                std::this_thread::sleep_for(kPumpTick);
            }
        });
    }

    ~StoreDial() { shutdown(); }

    StoreDial(const StoreDial&) = delete;
    StoreDial& operator=(const StoreDial&) = delete;

    bool ready() const { return manager_ != nullptr; }

    bool waitUp() const {
        const auto deadline = Clock::now() + kUpTimeout;
        auto* peer = manager_ ? manager_->link(peer_name_) : nullptr;
        while (peer != nullptr && Clock::now() < deadline) {
            if (peer->state() == link::LinkState::kUp) {
                return true;
            }
            std::this_thread::sleep_for(kPumpTick);
        }
        return false;
    }

    // Peer link-state observer (for diagnostics/orchestration; callers must not use it in place of
    // waiting -- after dialing, business calls are still judged by the call result).
    bool peerUp() const {
        auto* peer = manager_ ? manager_->link(peer_name_) : nullptr;
        return peer != nullptr && peer->state() == link::LinkState::kUp;
    }

    std::optional<std::vector<std::uint8_t>> call(std::vector<std::uint8_t> frame) {
        if (client_ == nullptr) {
            return std::nullopt;
        }
        return client_->call(frame, kRpcTimeout);
    }

    void shutdown() {
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        if (pump_.joinable()) {
            pump_.join();
        }
        client_.reset();
        manager_.reset();
        route_table_.reset();
    }

private:
    using Clock = std::chrono::steady_clock;

    static constexpr std::chrono::milliseconds kPumpTick{10};
    static constexpr std::chrono::seconds kUpTimeout{3};
    static constexpr std::chrono::milliseconds kRpcTimeout{3000};

    static std::uint64_t now_ms() {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                Clock::now().time_since_epoch()).count());
    }

    std::string peer_name_;
    std::unique_ptr<link::RouteTable> route_table_;
    std::unique_ptr<link::LinkManager> manager_;
    std::unique_ptr<apollo::net::linkrpc::RpcClient> client_;
    std::thread pump_;
    std::atomic<bool> running_{false};
};

} // namespace player_store

#endif // APOLLO_NET_LINK_HAS_JSON
