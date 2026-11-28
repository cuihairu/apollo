#include "login/m1_base_client.hpp"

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

// base client face, real implementation (POSIX): InterServerLink active endpoint + linkrpc
// RpcClient (same shape as the batch-1 gateway admission chain face). Single writer on the pump thread -- send/receive/association
// reclamation all happen on the pump tick; the synchronous wait of call happens on the caller thread (never call from this class's pump thread).
// The namespace opens outside the platform branch -- the Windows stub branch is also under login (same as m1_egress).

namespace {

namespace link = apollo::net::link;

class M1BaseClientImpl final : public M1BaseClient {
public:
    explicit M1BaseClientImpl(M1BaseClientConfig config)
        : config_(std::move(config)) {}

    ~M1BaseClientImpl() override {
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
        mc.self_name = config_.self_name;
        mc.route_version = link::route_version_from_hash(route_table_->schema_hash());
        mc.compat_route_versions = link::compat_route_versions_from_env();
        manager_ = std::make_unique<link::LinkManager>(mc);

        link::EndpointConfig ep;
        ep.name = config_.peer_name;  // Peer G-1 component name (handshake identity = its Link self_name)
        ep.host = config_.host;
        ep.port = config_.port;
        ep.role = link::EndpointRole::kActive;
        if (!manager_->add_endpoint(ep)) {
            manager_.reset();
            route_table_.reset();
            return false;
        }

        // The link object exists as soon as add_endpoint is called and is stable across reconnects -- route table/whitelist/
        // response handler are assembled once and not re-assembled on reconnect (rpc_channel.hpp discipline;
        // assembly must precede RpcClient construction -- missing assembly = response frames land as kUnknownId,
        // and the caller waits forever until timeout; batch-1 pitfall note).
        auto* peer = manager_->link(ep.name);
        peer->dispatcher().set_route_table(route_table_.get());
        peer->dispatcher().allow_domain("internal");  // Admit the RPC envelope family through the gate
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
        // Stop the pump before tearing down the face: after RpcClient removes the response handler the link is then destructed (in-flight
        // calls are closed out by the caller thread before stop -- guaranteed by the host stop order).
        client_.reset();
        manager_.reset();
        route_table_.reset();
    }

    std::optional<std::vector<std::uint8_t>> call(
        const std::vector<std::uint8_t>& frame,
        std::chrono::milliseconds timeout) override {
        if (client_ == nullptr) {
            return std::nullopt;  // Face not up (Windows / assembly degraded) = transport absent
        }
        return client_->call(frame, timeout);
    }

    bool peerUp() const override {
        auto* peer = const_cast<M1BaseClientImpl*>(this)->dialed_peer();
        return peer != nullptr && peer->state() == link::LinkState::kUp;
    }

private:
    link::InterServerLink* dialed_peer() {
        return manager_ ? manager_->link(config_.peer_name) : nullptr;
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

    M1BaseClientConfig config_;
    std::unique_ptr<link::RouteTable> route_table_;
    std::unique_ptr<link::LinkManager> manager_;
    std::unique_ptr<apollo::net::linkrpc::RpcClient> client_;
    std::thread pump_thread_;
    std::atomic<bool> running_{false};
};

} // namespace

std::unique_ptr<M1BaseClient> makeM1BaseClient(M1BaseClientConfig config) {
    auto client = std::make_unique<M1BaseClientImpl>(std::move(config));
    if (!client->start()) {
        return nullptr;  // Assembly missing (route table missing / Windows) = caller falls back to stub transport
    }
    return client;
}

#else // _WIN32

namespace {

class NullBaseClient final : public M1BaseClient {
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

std::unique_ptr<M1BaseClient> makeM1BaseClient(M1BaseClientConfig /*config*/) {
    // The link TCP substrate is not in this batch (POSIX only): Windows falls back to a null stub (start false
    // = face off; LoginServer assembly face has no #if).
    return std::make_unique<NullBaseClient>();
}

#endif // !_WIN32

} // namespace login
