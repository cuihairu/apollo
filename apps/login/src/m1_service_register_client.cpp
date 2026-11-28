#include "login/m1_service_register_client.hpp"

// Service-register dialing client, real implementation (L123 dialing next slice): LinkManager active endpoint dials
// the login service-register intake face + contract wire 964/965. The mechanism has zero internal threads -- the pump is driven by the host
// (tick hook / main-loop tick); both 964 sending and 965 bookkeeping happen inside the host pump context
// (same shape as cell_register_client, mirroring its lock-face discipline: the mutex guards only the booked-state snapshot and
// the ready field, and is not held across manager_->pump() -- the 965 handler is called synchronously inside pump,
// so re-entering the lock would deadlock).

#include "apollo/core/log/log_manager.h"
#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/link/route_table.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"

#include <chrono>
#include <fstream>
#include <mutex>
#include <sstream>
#include <utility>
#include <vector>

namespace login {

#if !defined(_WIN32)

namespace {

namespace link = apollo::net::link;
namespace wire = apollo::net::wire;
using apollo::contract::gen::MsgId;

constexpr std::uint16_t id_of(MsgId id) { return static_cast<std::uint16_t>(id); }
constexpr std::uint16_t kRegisterRequestId = id_of(MsgId::service_register_request);
constexpr std::uint16_t kRegisterReplyId = id_of(MsgId::service_register_reply);
constexpr char kLoginEndpoint[] = "login";  // Peer component name (login M1 endpoint self_name)

class M1ServiceRegisterClientImpl final : public M1ServiceRegisterClient {
public:
    explicit M1ServiceRegisterClientImpl(M1ServiceRegisterClientConfig config)
        : config_(std::move(config)) {
        if (config_.incarnation == 0) {
            config_.incarnation = steady_now_ms();  // Self-minted (monotonic; always increases on restart)
        }
        if (config_.self_name.empty()) {
            config_.self_name = "svc-" + std::to_string(config_.service_kind) +
                                "-" + std::to_string(config_.logical_id);
        }
    }

    bool start() override {
        if (manager_) {
            return true;  // Already running (idempotent)
        }
        // Entry validation surfaces explicitly (missing config/unreadable route table = refuse to start, no implicit fallback)
        if (config_.login_host.empty() || config_.login_port == 0
            || config_.logical_id == 0 || config_.route_json.empty()) {
            return false;
        }
        route_table_ = std::make_unique<link::RouteTable>();
        if (!load_route_table(*route_table_)) {
            route_table_.reset();
            return false;
        }

        link::LinkManagerConfig mc;
        mc.self_name = config_.self_name;  // peer self-reported name (replies route by name)
        mc.route_version = link::route_version_from_hash(route_table_->schema_hash());
        mc.compat_route_versions = link::compat_route_versions_from_env();
        manager_ = std::make_unique<link::LinkManager>(mc);

        link::EndpointConfig ep;
        ep.name = kLoginEndpoint;
        ep.host = config_.login_host;
        ep.port = config_.login_port;
        ep.role = link::EndpointRole::kActive;
        if (!manager_->add_endpoint(ep)) {
            manager_.reset();
            route_table_.reset();
            return false;
        }
        // The active-endpoint link object exists as soon as add_endpoint is called and is reused across reconnects -- the dispatcher face is
        // assembled once.
        auto& dispatcher = manager_->link(kLoginEndpoint)->dispatcher();
        dispatcher.set_route_table(route_table_.get());
        dispatcher.allow_domain("internal");
        dispatcher.set_handler(kRegisterReplyId,
                               [this](std::uint16_t, const std::uint8_t* data,
                                      std::size_t size) { handle_reply(data, size); });
        up_seen_ = false;
        return true;
    }

    void stop() override {
        manager_.reset();
        route_table_.reset();
        up_seen_ = false;
        std::lock_guard<std::mutex> lock(state_mutex_);
        state_ = M1ServiceRegisterState{};  // Host-intended shutdown: booked state resets with the new lifecycle
    }

    void pump(std::uint64_t now_ms) override {
        if (!manager_) {
            return;
        }
        manager_->pump(now_ms);  // 965 bookkeeping takes the lock itself inside handle_reply
        const bool up = link_up();
        // On kUp transition (first connect / reconnect after a break) send 964 immediately; while up, resend periodically (heartbeat_ms
        // interval) -- this idempotently refreshes login's last-heard and doubles as retry for lost 965 replies
        // (re-sent verdicts are idempotent on the intake face, so no retry storm).
        if (up && !up_seen_) {
            up_seen_ = true;
            send_register(now_ms);
        } else if (up && config_.heartbeat_ms > 0
                   && now_ms - last_send_ms_ >= config_.heartbeat_ms) {
            send_register(now_ms);
        } else if (!up) {
            up_seen_ = false;
        }
    }

    bool linkUp() const override { return link_up(); }

    M1ServiceRegisterState state() const override {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return state_;
    }

    void set_ready(bool ready) override {
        std::lock_guard<std::mutex> lock(state_mutex_);
        ready_ = ready;
    }

private:
    bool link_up() const {
        if (!manager_) {
            return false;
        }
        auto* l = manager_->link(kLoginEndpoint);
        return l != nullptr && l->state() == link::LinkState::kUp;
    }

    void send_register(std::uint64_t now_ms) {
        auto* l = manager_->link(kLoginEndpoint);
        if (l == nullptr) {
            return;
        }
        bool ready = true;
        std::uint64_t request_id = 0;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            ready = ready_;
            request_id = ++next_request_id_;  // starts at 1 -- 0 is reserved semantics
        }
        // 964 eight fields: request_id / kind / logical_id / incarnation / host /
        // port / compat / ready (the intake face decodes in the same order).
        std::vector<wire::FieldValue> fields(8);
        fields[0].integer = static_cast<std::int64_t>(request_id);
        fields[1].integer = config_.service_kind;
        fields[2].integer = static_cast<std::int64_t>(config_.logical_id);
        fields[3].integer = static_cast<std::int64_t>(config_.incarnation);
        fields[4].text = config_.advertise_host;
        fields[5].integer = config_.advertise_port;
        fields[6].integer = config_.compat;
        fields[7].integer = ready ? 1 : 0;
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kRegisterRequestId, fields, payload)) {
            return;
        }
        if (l->send(kRegisterRequestId, payload.data(), payload.size(),
                    link::SendClass::kReliable) == link::SendCode::kAccepted) {
            last_send_ms_ = now_ms;
            std::lock_guard<std::mutex> lock(state_mutex_);
            state_.sent = true;
            ++state_.attempts;
        }
    }

    void handle_reply(const std::uint8_t* data, std::size_t size) {
        std::vector<wire::FieldValue> fields;
        if (!wire::decode_payload(kRegisterReplyId, data, size, fields)
            || fields.size() != 6) {
            return;  // Truncated frames are not booked (rejection counting happens on the intake side)
        }
        M1ServiceRegisterState update;
        update.sent = true;
        update.replied = true;
        update.accepted = fields[1].integer != 0;
        update.code = static_cast<std::int32_t>(fields[2].integer);
        update.service_kind = static_cast<std::int32_t>(fields[3].integer);
        update.logical_id = static_cast<std::uint64_t>(fields[4].integer);
        update.detail = fields[5].text;
        std::uint64_t attempts;
        std::uint64_t replies;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            attempts = state_.attempts;  // Sent/reply counters are cumulative accounting -- the snapshot is
            replies = state_.replies + 1;  // replaced as a whole without resetting to zero (same as the attempts face)
            state_ = update;
            state_.attempts = attempts;
            state_.replies = replies;
        }
        // Verdicts surface as-is (host/ops read logs without flipping through tables) -- no re-judging, no self-halting.
        apollo::core::log::global_log_manager()
            .createLogger("service_register")
            ->info(std::string(update.accepted ? "service register accepted"
                                               : "service register rejected")
                   + ": code=" + std::to_string(update.code) + " kind="
                   + std::to_string(update.service_kind) + " id="
                   + std::to_string(update.logical_id) + " attempts="
                   + std::to_string(attempts));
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

    static std::uint64_t steady_now_ms() {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }

    M1ServiceRegisterClientConfig config_;
    std::unique_ptr<link::RouteTable> route_table_;
    std::unique_ptr<link::LinkManager> manager_;
    bool up_seen_ = false;
    std::uint64_t last_send_ms_ = 0;
    mutable std::mutex state_mutex_;
    M1ServiceRegisterState state_;
    bool ready_ = true;
    std::uint64_t next_request_id_ = 0;  // Single writer in the pump context (all sends happen inside pump)
};

} // namespace

std::unique_ptr<M1ServiceRegisterClient> makeM1ServiceRegisterClient(
    M1ServiceRegisterClientConfig config) {
    return std::make_unique<M1ServiceRegisterClientImpl>(std::move(config));
}

#else // _WIN32

std::unique_ptr<M1ServiceRegisterClient> makeM1ServiceRegisterClient(
    M1ServiceRegisterClientConfig /*config*/) {
    // The link TCP substrate is not in this batch (POSIX only): Windows falls back to a null stub (start false
    // = does not register; host assembly face has no #if).
    class NullServiceRegisterClient final : public M1ServiceRegisterClient {
    public:
        bool start() override { return false; }
        void stop() override {}
        void pump(std::uint64_t) override {}
        bool linkUp() const override { return false; }
        M1ServiceRegisterState state() const override { return {}; }
        void set_ready(bool) override {}
    };
    return std::make_unique<NullServiceRegisterClient>();
}

#endif // !_WIN32

} // namespace login
