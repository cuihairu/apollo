#include "gateway/ingress/session_admission_service.hpp"

#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/link/route_table.hpp"
#include "apollo/net/linkrpc/rpc_channel.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

namespace gateway {

namespace {

// Degraded-tolerance service (P4-4 batch 5: nng stub admission retired):
// rejects only empty tickets, admits any non-empty one — same seam as the
// stub era (stub transport always threw and was tolerated by catch); keep
// admitting until the ingress mainline is fully wired (P3-2 close out).
class DefaultSessionAdmissionService final : public SessionAdmissionService {
public:
    AdmissionResult admit(const AdmissionRequest& request) override {
        if (request.loginTicket.empty()) {
            return {false, "login ticket is empty"};
        }

        // Non-empty tickets remain admissible until the ingress mainline is
        // fully wired (P3-2).
        return {true, {}};
    }
};

// Link M1 admission service (P4-4 batch 1): an active endpoint dialing the
// login admission service plus the linkrpc correlation primitives. Owns its
// own pump thread (same shape as LogPushClient) — admission is a synchronous
// wait, so the pump must outlive the caller independently (the gateway's
// admission call site sits on the ingress host pump thread; pumping itself
// and waiting on itself = deadlock).
//
// Degradation contract, same seam as the stub era: unreachable transport or
// a malformed envelope is not escalated into a rejection (the admission
// surface being absent is not the same as the session being illegal; keep
// admitting until the ingress mainline is fully wired). Only an explicit
// login success=false rejects.
class LinkSessionAdmissionService final : public SessionAdmissionService {
public:
    LinkSessionAdmissionService(std::string host, std::uint16_t port,
                                std::string route_json, std::string self_name)
        : host_(std::move(host))
        , port_(port)
        , route_json_(std::move(route_json))
        , self_name_(std::move(self_name)) {}

    ~LinkSessionAdmissionService() override {
        shutdown();
    }

    bool start() {
#if !defined(_WIN32)
        if (running_.load(std::memory_order_acquire)) {
            return true;
        }
        route_table_ = std::make_unique<apollo::net::link::RouteTable>();
        if (!load_route_table(*route_table_)) {
            route_table_.reset();
            return false;  // surface assembly errors (empty path / bad JSON = refuse to start, caller falls back to stub)
        }

        apollo::net::link::LinkManagerConfig mc;
        mc.self_name = self_name_;  // this process's handshake identity (distinguishes peer keys across gateways)
        mc.route_version =
            apollo::net::link::route_version_from_hash(route_table_->schema_hash());
        mc.compat_route_versions = apollo::net::link::compat_route_versions_from_env();
        manager_ = std::make_unique<apollo::net::link::LinkManager>(mc);

        apollo::net::link::EndpointConfig ep;
        ep.name = "login";  // peer G-1 component name (handshake identity = its Link self_name)
        ep.host = host_;
        ep.port = port_;
        ep.role = apollo::net::link::EndpointRole::kActive;
        if (!manager_->add_endpoint(ep)) {
            manager_.reset();
            route_table_.reset();
            return false;
        }

        // The link object exists as soon as add_endpoint returns and stays
        // stable across reconnects — the route table / whitelist / response
        // handler are assembled once and not reassembled on reconnect
        // (rpc_channel.hpp discipline).
        auto* peer = manager_->link(ep.name);
        peer->dispatcher().set_route_table(route_table_.get());
        peer->dispatcher().allow_domain("internal");  // let the RPC envelope family through the gate
        client_ = std::make_unique<apollo::net::linkrpc::RpcClient>(*peer);

        running_.store(true, std::memory_order_release);
        pump_thread_ = std::thread([this]() {
            while (running_.load(std::memory_order_acquire)) {
                manager_->pump(now_ms());
                pump_admits();
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        });
        return true;
#else
        return false;  // link TCP base is POSIX-only — Windows falls back to the stub transport
#endif
    }

    void shutdown() override {
#if !defined(_WIN32)
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        if (pump_thread_.joinable()) {
            pump_thread_.join();
        }
        fail_pending_admits();  // late in-flight admits fail immediately (not dragged out to the caller's timeout)
        // Stop the pump before tearing down the surface: after RpcClient
        // detaches its response handler the link is destroyed with it
        // (in-flight admits are closed out by caller threads ahead of
        // shutdown — guaranteed by the host stop ordering).
        client_.reset();
        manager_.reset();
        route_table_.reset();
#endif
    }

    AdmissionResult admit(const AdmissionRequest& request) override {
        if (request.loginTicket.empty()) {
            return {false, "login ticket is empty"};
        }
        if (client_ == nullptr) {
            return {false, "login service unavailable"};
        }

        apollo::protocol::GatewayAssignRequest rpc_request;
        rpc_request.playerId = request.playerId;
        rpc_request.sessionId = request.sessionId;
        rpc_request.loginTicket = request.loginTicket;
        auto frame =
            apollo::protocol::MessageCodec::encode(rpc_request, request.sessionId);

        // The link core is single-threaded (zero internal locks): both
        // request acceptance and response arrival happen on this class's
        // pump thread. A direct send from the caller thread (call_async →
        // InterServerLink::send) racing a pump tick is unsynchronized UB
        // (the root cause of the macOS Debug CI SEGFAULT) — hand the request
        // over to the pump thread for acceptance while the caller waits
        // synchronously (same single-writer-in-pump discipline as logpush).
        auto slot = std::make_shared<AdmitSlot>();
        slot->frame = std::move(frame);
        slot->deadline = std::chrono::steady_clock::now() +
                         std::chrono::milliseconds(kTimeoutMs);
        {
            std::lock_guard<std::mutex> guard(admit_mutex_);
            admit_slots_.push_back(slot);
        }
        std::unique_lock<std::mutex> lock(slot->mutex);
        slot->cv.wait_until(lock, slot->deadline,
                            [&slot] { return slot->done; });
        lock.unlock();
        if (!slot->done || !slot->response) {
            // No admission without authoritative confirmation (timeout / shutdown / acceptance failure all the same terms).
            return {false, "login service unavailable"};
        }
        const auto& response = *slot->response;

        if (response.size() < sizeof(apollo::protocol::MessageHeader)) {
            return {false, "invalid login response"};
        }
        const auto header = apollo::protocol::MessageCodec::parseHeader(response);
        if (static_cast<apollo::protocol::MessageType>(header.type) !=
            apollo::protocol::MessageType::GATEWAY_ASSIGN_RESPONSE) {
            return {false, "invalid login response"};
        }
        try {
            apollo::protocol::GatewayAssignResponse parsed;
            const std::vector<std::uint8_t> body(response.begin() + sizeof(apollo::protocol::MessageHeader),
                                                 response.end());
            apollo::protocol::MessageCodec::decodeBody(body, parsed);
            if (!parsed.success) {
                return {false, "gateway admission rejected"};
            }
            return {true, {}};
        } catch (const std::exception&) {
            return {false, "invalid login response"};
        }
    }

private:
    // Caller ↔ pump-thread admit handoff slot: the pump thread accepts
    // (call_async/poll all occur on pump ticks, same terms as the
    // rpc_channel single-threaded tests); setting done wakes the waiter.
    struct AdmitSlot {
        std::vector<std::uint8_t> frame;   // full-frame request via MessageCodec
        std::chrono::steady_clock::time_point deadline;
        std::uint64_t corr = 0;            // pump-thread single writer (0 = not yet accepted)
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;                 // guarded by mutex
        std::optional<std::vector<std::uint8_t>> response;  // nullopt = failure / timeout
    };

    static constexpr std::uint32_t kTimeoutMs = 500;  // cap on the synchronous admission wait

    // Acceptance within a pump tick: new slots send a round (call_async),
    // in-flight slots collect a round (poll), and at the deadline the slot
    // is removed and completed (late responses are discarded by RpcClient's
    // late-response backstop).
    void pump_admits() {
        if (client_ == nullptr) {
            return;
        }
        std::vector<std::shared_ptr<AdmitSlot>> batch;
        {
            std::lock_guard<std::mutex> guard(admit_mutex_);
            batch.swap(admit_slots_);
        }
        const auto now = std::chrono::steady_clock::now();
        std::vector<std::shared_ptr<AdmitSlot>> requeue;
        for (auto& slot : batch) {
            if (slot->corr == 0) {
                slot->corr = client_->call_async(slot->frame);
            }
            if (slot->corr != 0) {
                if (auto response = client_->poll(slot->corr)) {
                    complete_admit(*slot, std::move(response));
                    continue;
                }
            }
            if (now >= slot->deadline) {
                if (slot->corr != 0) {
                    (void)client_->poll(slot->corr);  // remove from table (discard late response)
                }
                complete_admit(*slot, std::nullopt);
            } else {
                requeue.push_back(std::move(slot));
            }
        }
        if (!requeue.empty()) {
            std::lock_guard<std::mutex> guard(admit_mutex_);
            admit_slots_.insert(admit_slots_.end(),
                                std::make_move_iterator(requeue.begin()),
                                std::make_move_iterator(requeue.end()));
        }
    }

    static void complete_admit(AdmitSlot& slot,
                               std::optional<std::vector<std::uint8_t>> response) {
        std::lock_guard<std::mutex> guard(slot.mutex);
        slot.response = std::move(response);
        slot.done = true;
        slot.cv.notify_all();
    }

    // Shutdown tick: the pump has stopped, so unaccepted in-flight admits
    // fail immediately (waiters need not burn the full timeout).
    void fail_pending_admits() {
        std::vector<std::shared_ptr<AdmitSlot>> dropped;
        {
            std::lock_guard<std::mutex> guard(admit_mutex_);
            dropped.swap(admit_slots_);
        }
        for (auto& slot : dropped) {
            complete_admit(*slot, std::nullopt);
        }
    }

    bool load_route_table(apollo::net::link::RouteTable& table) {
        if (route_json_.empty()) {
            return false;
        }
        std::ifstream in(route_json_, std::ios::binary);
        if (!in) {
            return false;
        }
        std::ostringstream buffer;
        buffer << in.rdbuf();
#if APOLLO_NET_LINK_HAS_JSON
        return apollo::net::link::load_route_table_json(buffer.str(), table);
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

    std::string host_;
    std::uint16_t port_ = 0;
    std::string route_json_;
    std::string self_name_;  // this process's M1 handshake identity (unique among gateway processes)
#if !defined(_WIN32)
    // link transport base is POSIX-only (Windows factory returns start=false and falls back to stub; members share the same guard)
    std::unique_ptr<apollo::net::link::RouteTable> route_table_;
    std::unique_ptr<apollo::net::link::LinkManager> manager_;
    std::thread pump_thread_;
#endif
    std::unique_ptr<apollo::net::linkrpc::RpcClient> client_;
    std::atomic<bool> running_{false};
    std::mutex admit_mutex_;  // admit_slots_ mutex (caller ↔ pump-thread handoff)
    std::vector<std::shared_ptr<AdmitSlot>> admit_slots_;
};

} // namespace

std::unique_ptr<SessionAdmissionService> makeDefaultSessionAdmissionService() {
    return std::make_unique<DefaultSessionAdmissionService>();
}

std::unique_ptr<SessionAdmissionService> makeLinkSessionAdmissionService(
    const std::string& host, std::uint16_t port, const std::string& route_json,
    std::string self_name
) {
    // The factory does the assembly: start false = missing assembly (no
    // route table / Windows), return null and let the caller fall back to
    // stub transport (do not block process startup; prescription 1 terms).
    auto service = std::make_unique<LinkSessionAdmissionService>(
        host, port, route_json, std::move(self_name));
    if (!service->start()) {
        return nullptr;
    }
    return service;
}

} // namespace gateway
