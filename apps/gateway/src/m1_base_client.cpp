#include "gateway/m1_base_client.hpp"

#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/link/route_table.hpp"
#include "apollo/net/linkrpc/rpc_channel.hpp"
#include "apollo/core/log/log_manager.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <fstream>
#include <sstream>
#include <thread>
#include <utility>

namespace gateway {

#if !defined(_WIN32)

// Base client face, real implementation (POSIX): InterServerLink active
// endpoint + linkrpc RpcClient (same shape as the batch-3 login base client
// face). The namespace opens outside the platform branch — the Windows stub
// branch also belongs to gateway (same idiom as m1_route_client).

namespace {

namespace link = apollo::net::link;

apollo::core::log::Logger& glog() {
    return *apollo::core::log::global_log_manager().createLogger("gateway_m1_base_client");
}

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
            glog().warning("gateway base client route load failed: " + config_.route_json);
            return false;  // surface assembly errors (empty path/bad JSON = refuse to start, no implicit fallback)
        }

        link::LinkManagerConfig mc;
        mc.self_name = config_.self_name;  // This process's handshake identity (distinguishes the peer key across gateways)
        mc.route_version = link::route_version_from_hash(route_table_->schema_hash());
        mc.compat_route_versions = link::compat_route_versions_from_env();
        manager_ = std::make_unique<link::LinkManager>(mc);

        link::EndpointConfig ep;
        ep.name = "base";  // Peer G-1 component name (handshake identity = its Link self_name)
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
        // waits forever until timeout, a batch-1 gotcha). This link carries
        // both login activation and game Base forwarding, so the pump thread
        // cannot be started/stopped per call domain.
        auto* peer = manager_->link(ep.name);
        peer->dispatcher().set_route_table(route_table_.get());
        peer->dispatcher().allow_domain("internal");  // Gate the RPC envelope family in
        client_ = std::make_unique<apollo::net::linkrpc::RpcClient>(*peer);
        glog().info("gateway base client assembled self=gateway peer=base");
        client_->setResponseObserver(
            [this](std::uint64_t correlationId,
                   const std::optional<std::vector<std::uint8_t>>& response) {
                std::lock_guard<std::mutex> guard(pendingMutex_);
                const auto pending = pendingCalls_.find(correlationId);
                if (pending != pendingCalls_.end()) {
                    pending->second.response = response;
                }
            });

        running_.store(true, std::memory_order_release);
        pump_thread_ = std::thread([this]() {
            while (running_.load(std::memory_order_acquire)) {
                manager_->pump(now_ms());
                pumpPendingCalls();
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
        failPendingCalls();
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

    std::uint64_t callAsync(const std::vector<std::uint8_t>& frame,
                            std::chrono::milliseconds timeout,
                            ResponseFn onResponse) override {
        if (client_ == nullptr || !onResponse) {
            return 0;
        }
        const auto correlationId = client_->call_async(frame);
        if (correlationId == 0) {
            return 0;
        }

        PendingCall pending;
        pending.deadline = std::chrono::steady_clock::now() + timeout;
        pending.onResponse = std::move(onResponse);
        {
            std::lock_guard<std::mutex> guard(pendingMutex_);
            pendingCalls_.emplace(correlationId, std::move(pending));
        }
        return correlationId;
    }

    bool peerUp() const override {
        auto* peer = const_cast<M1BaseClientImpl*>(this)->manager_peer();
        return peer != nullptr && peer->state() == link::LinkState::kUp;
    }

private:
    struct PendingCall {
        std::chrono::steady_clock::time_point deadline;
        ResponseFn onResponse;
        std::optional<std::vector<std::uint8_t>> response;
    };

    link::InterServerLink* manager_peer() {
        return manager_ ? manager_->link("base") : nullptr;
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

    void pumpPendingCalls() {
        const auto now = std::chrono::steady_clock::now();
        std::vector<std::uint64_t> timedOut;
        std::vector<PendingCall> completed;
        {
            std::lock_guard<std::mutex> guard(pendingMutex_);
            for (auto it = pendingCalls_.begin(); it != pendingCalls_.end();) {
                auto& pending = it->second;
                if (pending.response.has_value()) {
                    completed.push_back(std::move(pending));
                    it = pendingCalls_.erase(it);
                } else if (now >= pending.deadline) {
                    timedOut.push_back(it->first);
                    completed.push_back(std::move(pending));
                    it = pendingCalls_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (auto& pending : completed) {
            pending.onResponse(std::move(pending.response));
        }
        if (client_ == nullptr) {
            return;
        }
        for (const auto correlationId : timedOut) {
            (void)client_->poll(correlationId);
        }
    }

    void failPendingCalls() {
        std::vector<ResponseFn> callbacks;
        {
            std::lock_guard<std::mutex> guard(pendingMutex_);
            callbacks.reserve(pendingCalls_.size());
            for (auto& [correlationId, pending] : pendingCalls_) {
                (void)correlationId;
                callbacks.push_back(std::move(pending.onResponse));
            }
            pendingCalls_.clear();
        }
        for (auto& onResponse : callbacks) {
            onResponse(std::nullopt);
        }
    }

    M1BaseClientConfig config_;
    std::unique_ptr<link::RouteTable> route_table_;
    std::unique_ptr<link::LinkManager> manager_;
    std::unique_ptr<apollo::net::linkrpc::RpcClient> client_;
    std::thread pump_thread_;
    std::atomic<bool> running_{false};
    std::mutex pendingMutex_;
    std::map<std::uint64_t, PendingCall> pendingCalls_;
};

} // namespace

std::unique_ptr<M1BaseClient> makeM1BaseClient(M1BaseClientConfig config) {
    auto client = std::make_unique<M1BaseClientImpl>(std::move(config));
    if (!client->start()) {
        return nullptr;  // Assembly missing (route table absent/Windows) = caller falls back to the tolerant face
    }
    return client;
}

#else // _WIN32

std::unique_ptr<M1BaseClient> makeM1BaseClient(M1BaseClientConfig /*config*/) {
    // The link TCP base stays out of this batch (POSIX only): returning null =
    // face absent (caller falls back to the tolerant face — face absent does not
    // mean the session is invalid, same contract as admission-face assembly
    // degradation).
    return nullptr;
}

#endif // !_WIN32

} // namespace gateway
