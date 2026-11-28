#include "gateway/m1_route_client.hpp"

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

namespace gateway {

#if !defined(_WIN32)

// Route-resolution client face, real implementation (POSIX): InterServerLink
// active endpoint + linkrpc RpcClient (same shape as the batch-3 login base
// client face). The namespace opens outside the platform branch — the Windows
// stub branch also belongs to gateway (same idiom as m1_egress).

namespace {

namespace link = apollo::net::link;

class M1RouteClientImpl final : public M1RouteClient {
public:
    explicit M1RouteClientImpl(M1RouteClientConfig config)
        : config_(std::move(config)) {}

    ~M1RouteClientImpl() override {
        stop();
    }

    bool start() override {
        if (running_.load(std::memory_order_acquire)) {
            return true;
        }
        route_table_ = std::make_unique<link::RouteTable>();
        if (!load_route_table(*route_table_)) {
            route_table_.reset();
            return false;  // surface assembly errors (empty path/bad JSON = refuse to start, no implicit fallback)
        }

        link::LinkManagerConfig mc;
        mc.self_name = config_.self_name;  // This process's handshake identity (distinguishes the peer key across gateways)
        mc.route_version = link::route_version_from_hash(route_table_->schema_hash());
        mc.compat_route_versions = link::compat_route_versions_from_env();
        manager_ = std::make_unique<link::LinkManager>(mc);

        link::EndpointConfig ep;
        ep.name = "login";  // Peer G-1 component name (handshake identity = its Link self_name)
        ep.host = config_.host;
        ep.port = config_.port;
        ep.role = link::EndpointRole::kActive;
        if (!manager_->add_endpoint(ep)) {
            manager_.reset();
            route_table_.reset();
            return false;
        }

        // The link object exists as soon as add_endpoint runs and stays stable
        // across reconnects — route table/whitelist/response handler are
        // installed once and not reinstalled on reconnect (rpc_channel.hpp
        // discipline; installation must precede RpcClient construction —
        // omission means response frames land as kUnknownId and the caller
        // waits forever until timeout, a batch-1 gotcha).
        auto* peer = manager_->link(ep.name);
        peer->dispatcher().set_route_table(route_table_.get());
        peer->dispatcher().allow_domain("internal");  // Gate the RPC envelope family in
        client_ = std::make_unique<apollo::net::linkrpc::RpcClient>(*peer);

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
        // Stop the pump before tearing down the face: after RpcClient removes
        // response handlers the link is destructed along with it (in-flight
        // calls are closed out by caller threads before stop — guaranteed by
        // the host stop ordering).
        client_.reset();
        manager_.reset();
        route_table_.reset();
    }

    std::optional<std::vector<std::uint8_t>> call(
        const std::vector<std::uint8_t>& frame,
        std::chrono::milliseconds timeout) override {
        if (client_ == nullptr) {
            return std::nullopt;  // Face not up (Windows/assembly degraded) = transport absent
        }
        return client_->call(frame, timeout);
    }

    bool peerUp() const override {
        auto* peer = const_cast<M1RouteClientImpl*>(this)->manager_peer();
        return peer != nullptr && peer->state() == link::LinkState::kUp;
    }

private:
    link::InterServerLink* manager_peer() {
        return manager_ ? manager_->link("login") : nullptr;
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

    M1RouteClientConfig config_;
    std::unique_ptr<link::RouteTable> route_table_;
    std::unique_ptr<link::LinkManager> manager_;
    std::unique_ptr<apollo::net::linkrpc::RpcClient> client_;
    std::thread pump_thread_;
    std::atomic<bool> running_{false};
};

} // namespace

std::unique_ptr<M1RouteClient> makeM1RouteClient(M1RouteClientConfig config) {
    auto client = std::make_unique<M1RouteClientImpl>(std::move(config));
    if (!client->start()) {
        return nullptr;  // Assembly missing (route table absent/Windows) = caller falls back to the stub transport
    }
    return client;
}

#else // _WIN32

namespace {

class NullRouteClient final : public M1RouteClient {
public:
    bool start() override { return false; }
    void stop() override {}
    std::optional<std::vector<std::uint8_t>> call(const std::vector<std::uint8_t>& /*frame*/,
                                                  std::chrono::milliseconds /*timeout*/) override {
        return std::nullopt;
    }
    bool peerUp() const override { return false; }
};

} // namespace

std::unique_ptr<M1RouteClient> makeM1RouteClient(M1RouteClientConfig /*config*/) {
    // The link TCP base stays out of this batch (POSIX only): Windows gets a
    // null stub (start false = face off, no #if in the GatewayServer assembly face).
    return std::make_unique<NullRouteClient>();
}

#endif // !_WIN32

} // namespace gateway
