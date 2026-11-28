#include "online_directory/m1_server.hpp"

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

namespace online_directory {

#if !defined(_WIN32)

// control-plane real implementation (POSIX): InterServerLink passive endpoint + linkrpc RpcServer
// (same shape as the batch ① admission face and the batch ③ base face; both dial-ins = peer_listener fan-out).
// The namespace opens outside the platform branch - the Windows stub branch is also baseappmgr (same as m1_egress).

namespace {

namespace link = apollo::net::link;

class M1ControlServerImpl final : public M1ControlServer {
public:
    M1ControlServerImpl(M1ControlServerConfig config, Handler handler)
        : config_(std::move(config))
        , handler_(std::move(handler)) {}

    ~M1ControlServerImpl() override {
        stop();
    }

    bool start() override {
        if (running_.load(std::memory_order_acquire)) {
            return true;
        }
        route_table_ = std::make_unique<link::RouteTable>();
        if (!load_route_table(*route_table_)) {
            route_table_.reset();
            return false;  // make assembly errors visible (empty path / bad JSON = refuse to start, no implicit fallback)
        }

        link::LinkManagerConfig mc;
        mc.self_name = "login";
        mc.route_version = link::route_version_from_hash(route_table_->schema_hash());
        mc.compat_route_versions = link::compat_route_versions_from_env();
        manager_ = std::make_unique<link::LinkManager>(mc);

        link::EndpointConfig ep;
        ep.name = "control";  // endpoint name is for the listener only - dial-ins register under their self-reported name
        ep.host = config_.host;
        ep.port = config_.port;
        ep.role = link::EndpointRole::kPassive;
        if (!manager_->add_endpoint(ep)) {
            manager_.reset();
            route_table_.reset();
            return false;
        }

        // acceptance assembly follows peer arrival (fan-out face; one install per dial-in, a reconnect = a new chain with the same
        // name passing through this assembly again). The login/gateway sides each register their handshake identity.
        rpc_server_ = std::make_unique<apollo::net::linkrpc::RpcServer>();
        manager_->set_peer_listener([this](link::InterServerLink& peer) {
            peer.dispatcher().set_route_table(route_table_.get());
            peer.dispatcher().allow_domain("internal");  // let the RPC envelope family through the gate
            rpc_server_->install(
                peer, [this](const std::uint8_t* frame, std::size_t size) {
                    return handler_ ? handler_(frame, size) : std::vector<std::uint8_t>{};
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
        manager_.reset();
        rpc_server_.reset();
        route_table_.reset();
    }

    std::uint16_t listenPort() const override {
        return manager_ ? manager_->endpoint_port("control") : 0;
    }

    std::size_t peerCount() const override {
        return manager_ ? manager_->peer_count("control") : 0;
    }

private:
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

    M1ControlServerConfig config_;
    Handler handler_;
    std::unique_ptr<link::RouteTable> route_table_;
    std::unique_ptr<link::LinkManager> manager_;
    std::unique_ptr<apollo::net::linkrpc::RpcServer> rpc_server_;
    std::thread pump_thread_;
    std::atomic<bool> running_{false};
};

} // namespace

std::unique_ptr<M1ControlServer> makeM1ControlServer(M1ControlServerConfig config,
                                                     M1ControlServer::Handler handler) {
    return std::make_unique<M1ControlServerImpl>(std::move(config), std::move(handler));
}

#else // _WIN32

std::unique_ptr<M1ControlServer> makeM1ControlServer(M1ControlServerConfig /*config*/,
                                                     M1ControlServer::Handler /*handler*/) {
    // link TCP substrate is not in this batch (POSIX only): Windows falls back to a null stub (start false
    // = face off, no #if at the ManagerApp assembly site).
    class NullControlServer final : public M1ControlServer {
    public:
        bool start() override { return false; }
        void stop() override {}
        std::uint16_t listenPort() const override { return 0; }
        std::size_t peerCount() const override { return 0; }
    };
    return std::make_unique<NullControlServer>();
}

#endif // !_WIN32

} // namespace online_directory
