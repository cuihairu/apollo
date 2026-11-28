#include "login/m1_service_register_server.hpp"

#include "apollo/core/log/log_manager.h"
#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/link/route_table.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"

#include <atomic>
#include <chrono>
#include <fstream>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

namespace login {

#if !defined(_WIN32)

namespace {

namespace link = apollo::net::link;
namespace wire = apollo::net::wire;
using apollo::contract::gen::MsgId;

constexpr std::uint16_t id_of(MsgId id) { return static_cast<std::uint16_t>(id); }

// Service-register intake face, real implementation (POSIX): InterServerLink passive endpoint + 964 raw frames
// dispatch (same as the World-side M1LinkServer 960 face). Single writer on the pump thread -- intake/verdict/
// reply all happen on the pump tick (inside the handler chain); the registry is owned by the host, and this face only accepts, it does not own.
class M1ServiceRegisterServerImpl final : public M1ServiceRegisterServer {
public:
    M1ServiceRegisterServerImpl(M1ServiceRegisterConfig config,
                                ServiceRegistry* registry,
                                PositionProjectionRegistry* projection_registry)
        : config_(std::move(config))
        , registry_(registry)
        , projection_registry_(projection_registry) {}

    ~M1ServiceRegisterServerImpl() override {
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
        ep.name = "services";  // Local handle name (peers dial in by address; identity = self-reported name in the handshake)
        ep.host = config_.host;
        ep.port = config_.port;
        ep.role = link::EndpointRole::kPassive;
        if (!manager_->add_endpoint(ep)) {
            manager_.reset();
            route_table_.reset();
            return false;
        }

        // Intake assembly follows peer bring-up (fan-out face: Base/World each dial in; reconnect = same name
        // new link re-runs this assembly). The peer self-reported name = link name (replies look up the link by name).
        manager_->set_peer_listener([this](link::InterServerLink& peer) {
            auto& dispatcher = peer.dispatcher();
            dispatcher.set_route_table(route_table_.get());
            dispatcher.allow_domain("internal");  // 964/968 internal domain whitelist
            dispatcher.set_handler(id_of(MsgId::service_register_request),
                                   [&peer, this](std::uint16_t,
                                                 const std::uint8_t* data,
                                                 std::size_t size) {
                                       handle_register_frame(peer.peer_name(),
                                                             data, size);
                                   });
            // 968 execution-position projection intake (L115; assembly injected along with projection_registry):
            // per-entry watermark verdicts on the same peer link -- no reply (watermark idempotence is itself the verdict carrier).
            if (projection_registry_ != nullptr) {
                dispatcher.set_handler(
                    id_of(MsgId::space_position_projection),
                    [this](std::uint16_t, const std::uint8_t* data,
                           std::size_t size) {
                        handle_projection_frame(data, size);
                    });
            }
        });

        running_.store(true, std::memory_order_release);
        pump_thread_ = std::thread([this]() {
            while (running_.load(std::memory_order_acquire)) {
                const auto now = now_ms();
                manager_->pump(now);
                // Heartbeat expiry window runs on the same pump thread as intake (registry single-writer discipline); the sweep tick takes
                // the post-pump current value (intake books entries inside the pump, timestamps are not earlier than this sweep tick). Sweeps surface
                // in logs -- directory shrink is an ops-visible event; silently dropping it would be undiagnosable.
                const auto swept =
                    registry_->sweep_expired(now_ms(), config_.heartbeat_timeout_ms);
                if (swept != 0) {
                    apollo::core::log::global_log_manager()
                        .createLogger("login_server")
                        ->info("service register expired: swept=" +
                               std::to_string(swept));
                }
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
        // Detach the pump thread before tearing down links (dangling handler faces disappear with the manager destructor).
        manager_.reset();
        route_table_.reset();
    }

    std::uint16_t listenPort() const override {
        return manager_ ? manager_->endpoint_port("services") : 0;
    }

    std::uint64_t rejectedFrames() const override {
        return rejected_.load(std::memory_order_acquire);
    }

private:
    // 964 intake: contract wire unpack -> synchronous registry verdict -> 965 reply back to the link by name.
    // request_id = 0 reserved (no reply, no registration, same as the 960 convention); truncated frames counted as rejected.
    void handle_register_frame(const std::string& peer, const std::uint8_t* data,
                               std::size_t size) {
        std::vector<wire::FieldValue> fields;
        if (!wire::decode_payload(id_of(MsgId::service_register_request), data, size,
                                  fields)
            || fields.size() != 8) {
            rejected_.fetch_add(1, std::memory_order_acq_rel);
            return;
        }
        const auto request_id = static_cast<std::uint64_t>(fields[0].integer);
        if (request_id == 0) {
            return;  // Reserved semantics: no reply, no registration
        }
        ServiceRegistration reg;
        reg.service_kind = static_cast<std::int32_t>(fields[1].integer);
        reg.logical_id = static_cast<std::uint64_t>(fields[2].integer);
        reg.incarnation = static_cast<std::uint64_t>(fields[3].integer);
        reg.host = fields[4].text;
        reg.port = static_cast<std::int32_t>(fields[5].integer);
        reg.compat = fields[6].integer;
        reg.ready = fields[7].integer != 0;
        reg.peer = peer;
        const auto verdict = registry_->register_service(reg, now_ms());
        if (verdict.accepted) {
            apollo::core::log::global_log_manager()
                .createLogger("login_server")
                ->info("service registered: kind=" +
                       std::to_string(reg.service_kind) + " id=" +
                       std::to_string(reg.logical_id) + " incarnation=" +
                       std::to_string(reg.incarnation) + " peer=" + peer);
        }
        send_reply(peer, request_id, verdict, reg);
    }

    // 965 reply (kReliable same as the 961 face): look up the link by peer self-reported name; unknown peer =
    // best-effort face (the caller's timeout face re-sends the verdict).
    void send_reply(const std::string& peer, std::uint64_t request_id,
                    const ServiceRegisterVerdict& verdict,
                    const ServiceRegistration& reg) {
        auto* link = manager_ ? manager_->link(peer) : nullptr;
        if (link == nullptr) {
            return;
        }
        std::vector<wire::FieldValue> fields(6);
        fields[0].integer = static_cast<std::int64_t>(request_id);
        fields[1].integer = verdict.accepted ? 1 : 0;
        fields[2].integer = verdict.code;
        fields[3].integer = reg.service_kind;
        fields[4].integer = static_cast<std::int64_t>(reg.logical_id);
        fields[5].text = verdict.detail;
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(id_of(MsgId::service_register_reply), fields,
                                  payload)) {
            return;
        }
        (void)link->send(id_of(MsgId::service_register_reply), payload.data(),
                         payload.size(), link::SendClass::kReliable);
    }

    // 968 intake: contract wire unpack -> watermark verdict applied in place. request_id semantics do not exist
    // (no reply); truncated frames counted as rejected same as the 964 face. Assertion source of truth = registry verdict count.
    // Nine fields (L120 topology producer wiring adds +topology_version; L122 gateway direct-connect endpoint discovery
    // adds +cell_host/+cell_port): truncated frames/old-version frames (eight fields) are likewise counted as rejected -- topology and endpoint
    // are both carrier fields; do not guess defaults for truncated frames.
    void handle_projection_frame(const std::uint8_t* data, std::size_t size) {
        std::vector<wire::FieldValue> fields;
        if (!wire::decode_payload(id_of(MsgId::space_position_projection), data,
                                  size, fields)
            || fields.size() != 9) {
            rejected_.fetch_add(1, std::memory_order_acq_rel);
            return;
        }
        SpacePositionProjection p;
        p.world_id = static_cast<std::int32_t>(fields[0].integer);
        p.space_id = static_cast<std::uint64_t>(fields[1].integer);
        p.cell_id = static_cast<std::uint64_t>(fields[2].integer);
        p.assignment_version = static_cast<std::uint64_t>(fields[3].integer);
        p.topology_version = static_cast<std::uint64_t>(fields[4].integer);
        p.management_epoch = static_cast<std::uint64_t>(fields[5].integer);
        p.ready = fields[6].integer != 0;
        p.cell_host = fields[7].text;
        p.cell_port = static_cast<std::uint32_t>(fields[8].integer);
        const auto verdict =
            projection_registry_->apply_projection(p, now_ms());
        if (verdict == ProjectionVerdict::kApplied
            || verdict == ProjectionVerdict::kTombstoned) {
            apollo::core::log::global_log_manager()
                .createLogger("login_server")
                ->info(std::string(verdict == ProjectionVerdict::kApplied
                                       ? "position projection applied"
                                       : "position projection tombstoned")
                       + ": world=" + std::to_string(p.world_id) + " space="
                       + std::to_string(p.space_id) + " cell="
                       + std::to_string(p.cell_id) + " version="
                       + std::to_string(p.assignment_version) + " topology="
                       + std::to_string(p.topology_version) + " cell_endpoint="
                       + p.cell_host + ":" + std::to_string(p.cell_port));
        }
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

    M1ServiceRegisterConfig config_;
    ServiceRegistry* registry_ = nullptr;
    PositionProjectionRegistry* projection_registry_ = nullptr;
    std::unique_ptr<link::RouteTable> route_table_;
    std::unique_ptr<link::LinkManager> manager_;
    std::thread pump_thread_;
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> rejected_{0};
};

} // namespace

std::unique_ptr<M1ServiceRegisterServer> makeM1ServiceRegisterServer(
    M1ServiceRegisterConfig config, ServiceRegistry* registry,
    PositionProjectionRegistry* projection_registry) {
    return std::make_unique<M1ServiceRegisterServerImpl>(std::move(config),
                                                         registry,
                                                         projection_registry);
}

#else // _WIN32

std::unique_ptr<M1ServiceRegisterServer> makeM1ServiceRegisterServer(
    M1ServiceRegisterConfig /*config*/, ServiceRegistry* /*registry*/,
    PositionProjectionRegistry* /*projection_registry*/) {
    // The link TCP substrate is not in this batch (POSIX only): Windows falls back to a null stub (start false
    // = face off; host assembly face has no #if).
    class NullServiceRegisterServer final : public M1ServiceRegisterServer {
    public:
        bool start() override { return false; }
        void stop() override {}
        std::uint16_t listenPort() const override { return 0; }
        std::uint64_t rejectedFrames() const override { return 0; }
    };
    return std::make_unique<NullServiceRegisterServer>();
}

#endif // !_WIN32

} // namespace login
