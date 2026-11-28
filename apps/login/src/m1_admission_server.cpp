#include "login/m1_admission_server.hpp"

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

namespace login {

#if !defined(_WIN32)

// Admission intake face, real implementation (POSIX): InterServerLink passive endpoint + linkrpc
// RpcServer. Single writer on the pump thread -- intake/reply all happen on the pump tick (inside the handler chain); the host
// (LoginServer) only manages the start/stop lifecycle.
// The namespace opens outside the platform branch -- the Windows stub branch is also under login (same as m1_egress).

namespace {

namespace link = apollo::net::link;

class M1AdmissionServerImpl final : public M1AdmissionServer {
public:
    M1AdmissionServerImpl(M1AdmissionConfig config, Handler handler)
        : config_(std::move(config))
        , handler_(std::move(handler)) {}

    ~M1AdmissionServerImpl() override {
        stop();
    }

    bool start() override {
        if (running_.load(std::memory_order_acquire)) {
            return true;
        }
        route_table_ = std::make_unique<link::RouteTable>();
        if (!load_route_table(*route_table_)) {
            route_table_.reset();
            return false;  // Assembly errors surface explicitly (empty path/bad JSON = refuse to start, no implicit fallback)
        }

        link::LinkManagerConfig mc;
        mc.self_name = "login";
        mc.route_version = link::route_version_from_hash(route_table_->schema_hash());
        mc.compat_route_versions = link::compat_route_versions_from_env();
        manager_ = std::make_unique<link::LinkManager>(mc);

        link::EndpointConfig ep;
        ep.name = "gateway";  // Peer G-1 component name (handshake identity = its Link self_name)
        ep.host = config_.host;
        ep.port = config_.port;
        ep.role = link::EndpointRole::kPassive;
        if (!manager_->add_endpoint(ep)) {
            manager_.reset();
            route_table_.reset();
            return false;
        }

        // Intake assembly follows peer bring-up (fan-out face; reconnect = same-name new link re-runs this assembly).
        rpc_server_ = std::make_unique<apollo::net::linkrpc::RpcServer>();
        peer_up_.store(false, std::memory_order_release);
        manager_->on_down([this](const std::string&, link::LinkDownReason) {
            peer_up_.store(false, std::memory_order_release);  // Single writer on the pump thread
        });
        manager_->set_peer_listener([this](link::InterServerLink& peer) {
            peer_up_.store(true, std::memory_order_release);  // Link kUp (pump thread)
            peer.dispatcher().set_route_table(route_table_.get());
            peer.dispatcher().allow_domain("internal");  // Admit the RPC envelope family through the gate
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
        // Detach the pump thread before tearing down links (the dangling handler faces of RpcServer/RpcClient
        // disappear along with the manager destructor).
        manager_.reset();
        rpc_server_.reset();
        route_table_.reset();
    }

    std::uint16_t listenPort() const override {
        return manager_ ? manager_->endpoint_port("gateway") : 0;
    }

    bool peerConnected() const override {
        // Snapshot maintained by the pump thread via on_up/on_down -- directly inspecting the manager link table across threads
        // concurrent with pump-tick migration/replacement is unsynchronized UB (root cause of the macOS Debug CI SEGFAULT).
        return peer_up_.load(std::memory_order_acquire);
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

    M1AdmissionConfig config_;
    Handler handler_;
    std::unique_ptr<link::RouteTable> route_table_;
    std::unique_ptr<link::LinkManager> manager_;
    std::unique_ptr<apollo::net::linkrpc::RpcServer> rpc_server_;
    std::thread pump_thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> peer_up_{false};  // Single writer on the pump thread (on_up/on_down snapshot)
};

} // namespace

std::unique_ptr<M1AdmissionServer> makeM1AdmissionServer(M1AdmissionConfig config,
                                                         M1AdmissionServer::Handler handler) {
    return std::make_unique<M1AdmissionServerImpl>(std::move(config), std::move(handler));
}

#else // _WIN32

std::unique_ptr<M1AdmissionServer> makeM1AdmissionServer(M1AdmissionConfig /*config*/,
                                                         M1AdmissionServer::Handler /*handler*/) {
    // The link TCP substrate is not in this batch (POSIX only): Windows falls back to a null stub (start false
    // = admission face off; LoginServer assembly face has no #if).
    class NullAdmissionServer final : public M1AdmissionServer {
    public:
        bool start() override { return false; }
        void stop() override {}
        std::uint16_t listenPort() const override { return 0; }
        bool peerConnected() const override { return false; }
    };
    return std::make_unique<NullAdmissionServer>();
}

#endif // !_WIN32

} // namespace login
