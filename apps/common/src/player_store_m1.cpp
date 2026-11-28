#include "player_store/m1_server.hpp"

#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/link/route_table.hpp"
#include "apollo/net/linkrpc/rpc_channel.hpp"

#include <atomic>
#include <chrono>
#include <fstream>
#include <sstream>
#include <thread>
#include <utility>

namespace player_store {

#if !defined(_WIN32)

// Real implementation of the base acceptance surface (POSIX): an InterServerLink passive
// endpoint plus a linkrpc RpcServer (same shape as the batch-(1) login admission surface).
// The pump thread is the sole writer - acceptance/replies all happen on pump ticks (inside
// the handler chain); the host (PlayerStore) only manages the start/stop lifecycle.
// The namespace opens outside the platform branch - the Windows stub branch is also base
// (same as m1_egress).

namespace {

namespace link = apollo::net::link;

class PlayerStoreLinkServerImpl final : public PlayerStoreLinkServer {
public:
    PlayerStoreLinkServerImpl(PlayerStoreLinkServerConfig config, Handler handler)
        : config_(std::move(config))
        , handler_(std::move(handler)) {}

    ~PlayerStoreLinkServerImpl() override {
        stop();
    }

    bool start() override {
        if (running_.load(std::memory_order_acquire)) {
            return true;
        }
        route_table_ = std::make_unique<link::RouteTable>();
        if (!load_route_table(*route_table_)) {
            route_table_.reset();
            return false;  // Surface assembly errors (empty path / bad JSON = refuse to start, with no implicit fallback)
        }

        link::LinkManagerConfig mc;
        mc.self_name = config_.self_name;
        mc.route_version = link::route_version_from_hash(route_table_->schema_hash());
        mc.compat_route_versions = link::compat_route_versions_from_env();
        manager_ = std::make_unique<link::LinkManager>(mc);

        link::EndpointConfig ep;
        ep.name = config_.endpoint_name;
        ep.host = config_.host;
        ep.port = config_.port;
        ep.role = link::EndpointRole::kPassive;
        if (!manager_->add_endpoint(ep)) {
            manager_.reset();
            route_table_.reset();
            return false;
        }

        // Acceptance assembly follows peers coming online (fan-out surface; a reconnect = a new link of the same name going through this assembly again).
        rpc_server_ = std::make_unique<apollo::net::linkrpc::RpcServer>();
        manager_->set_peer_listener([this](link::InterServerLink& peer) {
            peer.dispatcher().set_route_table(route_table_.get());
            peer.dispatcher().allow_domain("internal");  // Admit the RPC envelope family through the gate
            rpc_server_->install(
                peer, [this](const std::uint8_t* frame, std::size_t size) {
                    return handler_ ? handler_(frame, size)
                                    : std::vector<std::uint8_t>{};
                });
        });

        running_.store(true, std::memory_order_release);
        pump_thread_ = std::thread([this]() {
            while (running_.load(std::memory_order_acquire)) {
                manager_->pump(now_ms());
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        });
        return true;
    }

    void stop() override {
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        if (pump_thread_.joinable()) {
            pump_thread_.join();
        }
        // Join the pump thread before tearing down links (the RpcServer's dangling-handler
        // surface disappears together with the manager destructor; the host's stop order
        // guarantees in-flight handlers return first - the dispatchRequest maintenance gate
        // backstops late ticks).
        manager_.reset();
        rpc_server_.reset();
        route_table_.reset();
    }

    std::uint16_t listenPort() const override {
        return manager_ ? manager_->endpoint_port(config_.endpoint_name) : 0;
    }

    bool peerConnected() const override {
        auto* peer = const_cast<PlayerStoreLinkServerImpl*>(this)->login_peer();
        return peer != nullptr && peer->state() == link::LinkState::kUp;
    }

private:
    link::InterServerLink* login_peer() {
        return manager_ ? manager_->link(config_.endpoint_name) : nullptr;
    }

    bool load_route_table(link::RouteTable& table) {
        if (config_.route_json.empty()) {
            return false;
        }
        std::ifstream in(config_.route_json, std::ios::binary);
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

    static std::uint64_t now_ms() {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }

    PlayerStoreLinkServerConfig config_;
    Handler handler_;
    std::unique_ptr<link::RouteTable> route_table_;
    std::unique_ptr<link::LinkManager> manager_;
    std::unique_ptr<apollo::net::linkrpc::RpcServer> rpc_server_;
    std::thread pump_thread_;
    std::atomic<bool> running_{false};
};

} // namespace

std::unique_ptr<PlayerStoreLinkServer> makePlayerStoreLinkServer(PlayerStoreLinkServerConfig config,
                                               PlayerStoreLinkServer::Handler handler) {
    return std::make_unique<PlayerStoreLinkServerImpl>(std::move(config), std::move(handler));
}

#else // _WIN32

std::unique_ptr<PlayerStoreLinkServer> makePlayerStoreLinkServer(PlayerStoreLinkServerConfig /*config*/,
                                               PlayerStoreLinkServer::Handler /*handler*/) {
    // The link TCP base layer is out of this batch (POSIX only): Windows falls back to a
    // null stub (start false = surface disabled; the PlayerStore assembly surface has no
    // #if).
    class NullPlayerStore final : public PlayerStoreLinkServer {
    public:
        bool start() override { return false; }
        void stop() override {}
        std::uint16_t listenPort() const override { return 0; }
        bool peerConnected() const override { return false; }
    };
    return std::make_unique<NullPlayerStore>();
}

#endif // !_WIN32

} // namespace player_store
