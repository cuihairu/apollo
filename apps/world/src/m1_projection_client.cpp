#include "world_app/m1_projection_client.hpp"

// Real implementation of the execution-position projection publisher (L115
// first position-projection slice, contract 968): a LinkManager active endpoint
// dials the login service-registration acceptance face and sends raw 968 frames.
// No internal threads -- the pump is driven by the host (manager_pre_tick hook),
// and publish is called directly from WorldApp's assignment/release paths in
// the manager pump context; publish/pump/mirror are all serialized on one
// thread, lock-free (mirror the thread-discipline section of
// m1_projection_client.hpp). 968 has no acknowledgement face -- adjudication is
// idempotent by watermark on the directory side; this end neither retries nor
// accounts acknowledgements (link-down gaps converge via full mirror replay on
// kUp).

#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/link/route_table.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"

#include <chrono>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <utility>
#include <vector>

namespace world_app {

#if !defined(_WIN32)

namespace {

namespace link = apollo::net::link;
namespace wire = apollo::net::wire;
using apollo::contract::gen::MsgId;

constexpr std::uint16_t id_of(MsgId id) { return static_cast<std::uint16_t>(id); }
constexpr std::uint16_t kProjectionId = id_of(MsgId::space_position_projection);
constexpr char kLoginEndpoint[] = "login-proj";  // peer component name (the
                                                 // login passive endpoint
                                                 // routes by handshake-advertised
                                                 // name; this link name is
                                                 // independent of the 964
                                                 // registration chain)

// Mirror entry (the currently committed view; kUp replay source of truth)
struct MirrorEntry {
    std::uint64_t space_id = 0;
    std::uint64_t cell_id = 0;
    std::uint64_t assignment_version = 0;
    std::uint64_t topology_version = 0;
    std::uint64_t management_epoch = 0;
    // The owning cell's M1 listen endpoint (L122 endpoint-discovery face;
    // empty/0 = undeclared)
    std::string cell_host;
    std::uint32_t cell_port = 0;
};

class M1PositionProjectionClientImpl final : public M1PositionProjectionClient {
public:
    explicit M1PositionProjectionClientImpl(M1PositionProjectionConfig config)
        : config_(std::move(config)) {
        if (config_.self_name.empty()) {
            config_.self_name = "world-proj-" + std::to_string(config_.world_id);
        }
    }

    bool start() override {
        if (manager_) {
            return true;  // already running (idempotent)
        }
        // Entry validation is explicit (missing config or unreadable route
        // table = refuse to start, with no implicit fallback)
        if (config_.login_host.empty() || config_.login_port == 0
            || config_.world_id == 0 || config_.route_json.empty()) {
            return false;
        }
        route_table_ = std::make_unique<link::RouteTable>();
        if (!load_route_table(*route_table_)) {
            route_table_.reset();
            return false;
        }

        link::LinkManagerConfig mc;
        mc.self_name = config_.self_name;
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
        // 968 is one-way: no downlink handler is wired (the directory sends no
        // acknowledgement; adjudication uses the directory-side watermark).
        up_seen_ = false;
        return true;
    }

    void stop() override {
        manager_.reset();
        route_table_.reset();
        up_seen_ = false;
    }

    void pump(std::uint64_t now_ms) override {
        if (!manager_) {
            return;
        }
        manager_->pump(now_ms);
        // A kUp transition (first connect or reconnect after link-down) triggers
        // a full mirror replay (D05 §1.2 directory restart rebuild -- same-version
        // idempotence converges on the directory side; replay does not
        // double-account).
        const bool up = link_up();
        if (up && !up_seen_) {
            up_seen_ = true;
            replay_mirror();
        } else if (!up) {
            up_seen_ = false;
        }
    }

    bool linkUp() const override { return link_up(); }

    void publish(std::uint64_t space_id, std::uint64_t cell_id,
                 std::uint64_t assignment_version,
                 std::uint64_t topology_version,
                 std::uint64_t management_epoch,
                 const std::string& cell_host, std::uint32_t cell_port,
                 bool ready) override {
        // Mirror first (the replay source of truth): insert the claim / erase the
        // tombstone. The mirror is World's current committed view; a claim with
        // version 0 is an illegal publication (962 versions start at 1) and is
        // not accounted.
        if (ready && cell_id != 0) {
            if (assignment_version == 0) {
                return;
            }
            mirror_[space_id] = MirrorEntry{space_id, cell_id,
                                            assignment_version,
                                            topology_version, management_epoch,
                                            cell_host, cell_port};
        } else if (!ready && cell_id == 0) {
            mirror_.erase(space_id);
        } else {
            return;  // ready/cell_id mismatch: decoupled-face violation, no publish and no accounting
        }
        send_frame(space_id, cell_id, assignment_version,
                   topology_version, management_epoch,
                   cell_host, cell_port, ready);
    }

    M1PositionProjectionState state() const override {
        M1PositionProjectionState s;
        s.sent = state_.sent;
        s.replays = state_.replays;
        s.mirrored = mirror_.size();
        return s;
    }

private:
    bool link_up() const {
        if (!manager_) {
            return false;
        }
        auto* l = manager_->link(kLoginEndpoint);
        return l != nullptr && l->state() == link::LinkState::kUp;
    }

    void replay_mirror() {
        ++state_.replays;
        for (const auto& kv : mirror_) {
            const auto& e = kv.second;
            send_frame(e.space_id, e.cell_id, e.assignment_version,
                       e.topology_version, e.management_epoch,
                       e.cell_host, e.cell_port, true);
        }
    }

    void send_frame(std::uint64_t space_id, std::uint64_t cell_id,
                    std::uint64_t assignment_version,
                    std::uint64_t topology_version,
                    std::uint64_t management_epoch,
                    const std::string& cell_host, std::uint32_t cell_port,
                    bool ready) {
        auto* l = manager_ ? manager_->link(kLoginEndpoint) : nullptr;
        if (l == nullptr) {
            return;  // not started or link absent: mirror first, kUp replay delivers later
        }
        // 968 nine fields: world_id / space_id / cell_id / assignment_version /
        // topology_version / management_epoch / ready / cell_host / cell_port
        // (the acceptance face decodes in the same order; the endpoint payload
        // domain is carried through with the ownership facts frame by frame).
        std::vector<wire::FieldValue> fields(9);
        fields[0].integer = config_.world_id;
        fields[1].integer = static_cast<std::int64_t>(space_id);
        fields[2].integer = static_cast<std::int64_t>(cell_id);
        fields[3].integer = static_cast<std::int64_t>(assignment_version);
        fields[4].integer = static_cast<std::int64_t>(topology_version);
        fields[5].integer = static_cast<std::int64_t>(management_epoch);
        fields[6].integer = ready ? 1 : 0;
        fields[7].text = cell_host;
        fields[8].integer = static_cast<std::int64_t>(
            static_cast<std::int32_t>(cell_port));
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kProjectionId, fields, payload)) {
            return;
        }
        if (l->send(kProjectionId, payload.data(), payload.size(),
                    link::SendClass::kReliable) == link::SendCode::kAccepted) {
            ++state_.sent;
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

    M1PositionProjectionConfig config_;
    std::unique_ptr<link::RouteTable> route_table_;
    std::unique_ptr<link::LinkManager> manager_;
    bool up_seen_ = false;
    std::unordered_map<std::uint64_t, MirrorEntry> mirror_;
    M1PositionProjectionState state_;  // written on the pump thread; state() reads on that same thread
};

} // namespace

std::unique_ptr<M1PositionProjectionClient> makeM1PositionProjectionClient(
    M1PositionProjectionConfig config) {
    return std::make_unique<M1PositionProjectionClientImpl>(std::move(config));
}

#else // _WIN32

namespace {

// Windows: the link TCP underlayer is outside this batch (POSIX only) -- mirror
// accounting continues as normal (the replay source of truth is not distorted
// by the face being off), while the send face is permanently absent (kUp never
// occurs = zero sends).
class NullPositionProjectionClient final : public M1PositionProjectionClient {
public:
    bool start() override { return false; }
    void stop() override {}
    void pump(std::uint64_t) override {}
    bool linkUp() const override { return false; }
    void publish(std::uint64_t space_id, std::uint64_t cell_id,
                 std::uint64_t assignment_version, std::uint64_t,
                 std::uint64_t, const std::string&, std::uint32_t,
                 bool ready) override {
        if (ready && cell_id != 0 && assignment_version != 0) {
            mirror_[space_id] = assignment_version;
        } else if (!ready && cell_id == 0) {
            mirror_.erase(space_id);
        }
    }
    M1PositionProjectionState state() const override {
        M1PositionProjectionState s;
        s.mirrored = mirror_.size();
        return s;
    }

private:
    std::unordered_map<std::uint64_t, std::uint64_t> mirror_;
};

} // namespace

std::unique_ptr<M1PositionProjectionClient> makeM1PositionProjectionClient(
    M1PositionProjectionConfig /*config*/) {
    return std::make_unique<NullPositionProjectionClient>();
}

#endif // !_WIN32

} // namespace world_app
