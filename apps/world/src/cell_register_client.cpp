#include "world_app/cell_register_client.hpp"

#if !defined(_WIN32)

// The real cell-side registration implementation (L101 registration sub-slice):
// a LinkManager active endpoint dials World's M1 acceptance surface and speaks
// contract wire 960/961. The mechanism has zero internal threads — the pump is
// driven by the host (the cell role's pre-tick hook), and both the 960 send and
// the 961 bookkeeping happen inside the host pump context.
//
// Locking surface: state_ and the self-reported fields (drain / load / ready) are
// read and written across threads (the state() observation surface); the mutex
// guards only those few fields — never hold it across manager_->pump() (the 961
// handler calls back synchronously inside the pump, so re-entering the lock would
// deadlock). manager_ lives on the host pump thread (start/stop/pump on the same
// thread) and is accessed without the lock.

#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "world_app/acceptance_queue.hpp"
#include "apollo_contract.h"

#include <chrono>
#include <fstream>
#include <mutex>
#include <sstream>
#include <utility>
#include <vector>

namespace world_app {

namespace {

namespace link = apollo::net::link;
namespace wire = apollo::net::wire;
using apollo::contract::gen::MsgId;

constexpr std::uint16_t id_of(MsgId id) { return static_cast<std::uint16_t>(id); }
constexpr std::uint16_t kRegisterRequestId = id_of(MsgId::cell_register_request);
constexpr std::uint16_t kRegisterReplyId = id_of(MsgId::cell_register_reply);
constexpr std::uint16_t kSpaceAssignId = id_of(MsgId::cell_space_assign);
constexpr std::uint16_t kSpaceReportId = id_of(MsgId::cell_space_report);
constexpr std::uint16_t kSpaceReclaimId = id_of(MsgId::cell_space_reclaim_done);
constexpr std::uint16_t kDebugEvalRequestId = id_of(MsgId::debug_eval_request);
constexpr std::uint16_t kModuleRolloutRequestId = id_of(MsgId::module_rollout_request);
constexpr std::uint16_t kWorldDrainRequestId = id_of(MsgId::world_drain_request);
constexpr std::uint16_t kInternalEnvelopeId = id_of(MsgId::internal_envelope);
constexpr std::uint16_t kEvalResultId = id_of(MsgId::debug_eval_result);
constexpr std::uint16_t kRolloutReplyId = id_of(MsgId::module_rollout_reply);
constexpr std::uint16_t kDrainReplyId = id_of(MsgId::world_drain_reply);
constexpr std::uint16_t kIntentAckId = id_of(MsgId::cell_intent_ack);
constexpr std::uint16_t kClientDeliverId = id_of(MsgId::client_deliver);
constexpr std::uint16_t kSquadValidationRequestId = id_of(MsgId::squad_validation_request);
constexpr std::uint16_t kSquadValidationReplyId = id_of(MsgId::squad_validation_reply);
constexpr std::uint16_t kSquadCredentialBundleId = id_of(MsgId::squad_credential_bundle);

class CellRegisterClientImpl final : public CellRegisterClient {
public:
    explicit CellRegisterClientImpl(CellRegisterConfig config)
        : config_(std::move(config)) {
        if (config_.start_epoch == 0) {
            config_.start_epoch = steady_now_ms();  // self-minted (monotonic, strictly increases on restart)
        }
    }

    bool start() override {
        if (manager_) {
            return true;  // already running (idempotent)
        }
        // Make entry validation visible (missing config / unreadable route table = refuse to
        // start, no implicit fallback)
        if (config_.world_host.empty() || config_.world_port == 0
            || config_.cell_id == 0 || config_.route_json.empty()) {
            return false;
        }
        route_table_ = std::make_unique<link::RouteTable>();
        std::ifstream in(config_.route_json, std::ios::binary);
        if (!in) {
            route_table_.reset();
            return false;
        }
        std::ostringstream buffer;
        buffer << in.rdbuf();
        if (!link::load_route_table_json(buffer.str(), *route_table_)) {
            route_table_.reset();
            return false;
        }

        link::LinkManagerConfig mc;
        mc.self_name = "cell-" + std::to_string(config_.cell_id);  // self-reported peer name
        mc.route_version = link::route_version_from_hash(route_table_->schema_hash());
        mc.compat_route_versions = link::compat_route_versions_from_env();
        mc.authority_epoch = config_.authority_epoch;  // 0 = self-minted by the process
        manager_ = std::make_unique<link::LinkManager>(mc);

        link::EndpointConfig ep;
        ep.name = "world";  // peer component name (World M1 endpoint self_name)
        ep.host = config_.world_host;
        ep.port = config_.world_port;
        ep.role = link::EndpointRole::kActive;
        if (!manager_->add_endpoint(ep)) {
            manager_.reset();
            route_table_.reset();
            return false;
        }
        // The active endpoint's link object exists as soon as add_endpoint runs and
        // reconnects reuse the same link, so wiring the dispatch surface once is enough
        // (the peer_listener scenario of passive fan-out does not apply; see the
        // link_manager.hpp header note).
        auto& dispatcher = manager_->link("world")->dispatcher();
        dispatcher.set_route_table(route_table_.get());
        dispatcher.allow_domain("internal");
        dispatcher.set_handler(
            kRegisterReplyId,
            [this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
                handle_reply(data, size);
            });
        dispatcher.set_handler(
            kSpaceAssignId,
            [this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
                handle_assign(data, size);
            });
        dispatcher.set_handler(
            kDebugEvalRequestId,
            [this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
                handle_debug_eval(data, size);
            });
        dispatcher.set_handler(
            kModuleRolloutRequestId,
            [this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
                handle_module_rollout(data, size);
            });
        dispatcher.set_handler(
            kWorldDrainRequestId,
            [this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
                handle_world_drain(data, size);
            });
        dispatcher.set_handler(
            kInternalEnvelopeId,
            [this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
                handle_intent_payload(data, size);
            });
        // Squad validation relay (acceptance-reroute batch): World relays the
        // Base's 973 verdict and per-member 976 credential frames back over the
        // registration connection; both fire the host listeners (973 acceptance
        // correlates the launch-pending entry; 976 enters the credential table).
        dispatcher.set_handler(
            kSquadValidationReplyId,
            [this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
                handle_squad_validation_reply(data, size);
            });
        dispatcher.set_handler(
            kSquadCredentialBundleId,
            [this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
                handle_squad_credential(data, size);
            });
        up_seen_ = false;
        down_since_ms_ = 0;
        freeze_signaled_ = false;
        return true;
    }

    void stop() override {
        manager_.reset();
        route_table_.reset();
        up_seen_ = false;
        down_since_ms_ = 0;
        freeze_signaled_ = false;
        std::lock_guard<std::mutex> lock(state_mutex_);
        state_.frozen = false;  // host-intended shutdown: frozen state resets with the new lifecycle
    }

    void pump(std::uint64_t now_ms) override {
        if (!manager_) {
            return;
        }
        manager_->pump(now_ms);  // 961 bookkeeping takes the lock itself inside handle_reply
        const bool up = link_up();
        // Lost-link grace (L101 lost-link policy slice): counted from the moment of
        // down (a loss period after having been up at least once); freeze once when
        // the window is exceeded. kUp clears the counter and restarts the count
        // (unfreezing still requires a 961 re-adjudication — see handle_reply; link
        // recovery alone does not unfreeze). Never having connected does not count
        // as lost link (there is no existing authorization to lose).
        if (up) {
            down_since_ms_ = 0;
        } else {
            if (down_since_ms_ == 0) {
                down_since_ms_ = now_ms;
            }
            if (config_.link_grace_ms > 0 && !freeze_signaled_
                && now_ms - down_since_ms_ >= config_.link_grace_ms) {
                fire_freeze(LinkFreezeReason::kGraceExpired);
            }
        }
        // A kUp transition (first connection / reconnect after loss) sends 960
        // immediately; while up, a periodic heartbeat (heartbeat_ms interval) re-sends
        // 960 — an idempotent refresh of World's last-heard that also retries a lost
        // 961 receipt (re-send adjudication is idempotent on the acceptance side, so
        // no retry storm).
        if (up && !up_seen_) {
            up_seen_ = true;
            send_register(now_ms);
        } else if (up && config_.heartbeat_ms > 0
                   && steady_now_ms() - last_send_ms_ >= config_.heartbeat_ms) {
            send_register(now_ms);
        } else if (!up) {
            up_seen_ = false;
        }
    }

    bool linkUp() const override { return link_up(); }

    std::vector<link::LinkSnapshot> snapshot_links() const override {
        return manager_ ? manager_->snapshot_links()
                        : std::vector<link::LinkSnapshot>{};
    }

    CellRegisterState state() const override {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return state_;
    }

    void setReportedDrainState(std::int32_t drain_state) override {
        std::lock_guard<std::mutex> lock(state_mutex_);
        reported_drain_state_ = drain_state;
    }

    void setReportedLoad(std::int32_t load) override {
        std::lock_guard<std::mutex> lock(state_mutex_);
        reported_load_ = load;
    }

    void setReportedReady(bool ready) override {
        std::lock_guard<std::mutex> lock(state_mutex_);
        reported_ready_ = ready;
    }

    void setSpaceAssignListener(SpaceAssignListener fn) override {
        std::lock_guard<std::mutex> lock(state_mutex_);
        assign_listener_ = std::move(fn);
    }

    void set_debug_eval_listener(DebugEvalListener fn) override {
        std::lock_guard<std::mutex> lock(state_mutex_);
        debug_eval_listener_ = std::move(fn);
    }

    void set_module_rollout_listener(ModuleRolloutListener fn) override {
        std::lock_guard<std::mutex> lock(state_mutex_);
        module_rollout_listener_ = std::move(fn);
    }

    void set_world_drain_listener(WorldDrainListener fn) override {
        std::lock_guard<std::mutex> lock(state_mutex_);
        world_drain_listener_ = std::move(fn);
    }

    void set_intent_listener(IntentPayloadListener fn) override {
        std::lock_guard<std::mutex> lock(state_mutex_);
        intent_listener_ = std::move(fn);
    }

    void set_squad_validation_listener(SquadValidationListener fn) override {
        std::lock_guard<std::mutex> lock(state_mutex_);
        squad_validation_listener_ = std::move(fn);
    }

    void set_squad_credential_listener(SquadCredentialListener fn) override {
        std::lock_guard<std::mutex> lock(state_mutex_);
        squad_credential_listener_ = std::move(fn);
    }

    void sendSquadValidationRequest(std::uint64_t request_id, std::uint64_t party_id,
                                    std::uint64_t instance_id, std::uint64_t cell_id,
                                    const std::string& members_csv) override {
        // 972 upstream (acceptance-reroute batch): sent Reliable over the
        // registration connection; link not up / refused send = best-effort skip
        // (the launch stays accepted; enter reports CredentialMissing until the
        // wire credential lands — retry semantics belong to a later batch).
        auto* l = manager_ ? manager_->link("world") : nullptr;
        if (l == nullptr || request_id == 0
            || l->state() != link::LinkState::kUp) {
            return;
        }
        std::vector<wire::FieldValue> f(5);
        f[0].integer = static_cast<std::int64_t>(request_id);
        f[1].integer = static_cast<std::int64_t>(party_id);
        f[2].integer = static_cast<std::int64_t>(instance_id);
        f[3].integer = static_cast<std::int64_t>(cell_id);
        f[4].text = members_csv;
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kSquadValidationRequestId, f, payload)) {
            return;
        }
        (void)l->send(kSquadValidationRequestId, payload.data(), payload.size(),
                      link::SendClass::kReliable);
    }

    void set_link_freeze_listener(LinkFreezeListener fn) override {
        std::lock_guard<std::mutex> lock(state_mutex_);
        freeze_listener_ = std::move(fn);
    }

    void set_readmit_listener(ReadmitListener fn) override {
        std::lock_guard<std::mutex> lock(state_mutex_);
        readmit_listener_ = std::move(fn);
    }

    std::size_t space_assign_count() const override {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return applied_assigns_.size();
    }

private:
    bool link_up() const {
        if (!manager_) {
            return false;
        }
        auto* l = manager_->link("world");
        return l != nullptr && l->state() == link::LinkState::kUp;
    }

    void send_register(std::uint64_t now_ms) {
        auto* l = manager_ ? manager_->link("world") : nullptr;
        if (l == nullptr) {
            return;
        }
        std::vector<wire::FieldValue> f(11);
        f[0].integer = static_cast<std::int64_t>(++next_request_id_);  // 0 reserved
        f[1].integer = static_cast<std::int64_t>(config_.cell_id);
        f[2].integer = static_cast<std::int64_t>(config_.start_epoch);
        f[3].text = config_.advertise_host;
        f[4].integer = config_.advertise_port;
        f[5].integer = config_.capabilities;  // declared capability bits (L134; 0 = none declared)
        f[6].integer = config_.declared_compat != 0 ? config_.declared_compat
                                                    : contract_compat_projection();
        // Contract compat projection (declared in the same batch; config 0 = this
        // process's projection, an explicit value = e2e fault-injection seam)
        f[7].integer = reported_load();       // load (injected by the host; 0 = idle default)
        f[8].integer = reported_drain_state();
        f[9].integer = reported_ready() ? 1 : 0;  // ready = kernel may be assigned (frozen means yield)
        f[10].text = config_.credential;       // self-asserted startup credential (L109 credential surface)
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kRegisterRequestId, f, payload)) {
            return;
        }
        if (l->send(kRegisterRequestId, payload.data(), payload.size(),
                    link::SendClass::kReliable)
            != link::SendCode::kAccepted) {
            return;  // transient such as a full queue — resend on the next transition/heartbeat beat
        }
        last_send_ms_ = steady_now_ms();  // heartbeat beat reference (advanced only on successful send)
        std::lock_guard<std::mutex> lock(state_mutex_);
        state_.sent = true;
        ++state_.attempts;
    }

    void handle_reply(const std::uint8_t* data, std::size_t size) {
        std::vector<wire::FieldValue> fields;
        if (!wire::decode_payload(kRegisterReplyId, data, size, fields)
            || fields.size() != 6) {
            return;  // truncated frame = dropped on the best-effort surface (ledger untouched;
                     // the acceptance side has already counted the rejection)
        }
        // Adjudication bookkeeping + lost-link re-check (L101 lost-link slice): accepted
        // (code 1/2) = World re-approves this endpoint → trigger unfreeze if it was
        // frozen (link recovery alone does not unfreeze — the re-check defers to the
        // adjudication); code 3 (stale epoch replaced) / code 5 (contract compat
        // projection mismatch) / code 6 (credential mismatch) = World has quarantined
        // this executor → self-freeze, and it must keep producing no authoritative side
        // effects. Listeners are called back outside the lock.
        const bool accepted = fields[1].integer != 0;
        const auto code = static_cast<std::int32_t>(fields[2].integer);
        LinkFreezeListener freeze_fn;
        LinkFreezeReason freeze_reason = LinkFreezeReason::kGraceExpired;
        ReadmitListener readmit_fn;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            state_.replied = true;
            state_.accepted = accepted;
            state_.code = code;
            state_.management_epoch = static_cast<std::uint64_t>(fields[3].integer);
            state_.assigned_cell_id = static_cast<std::uint64_t>(fields[4].integer);
            state_.detail = fields[5].text;
            ++state_.replies;
            if (accepted && freeze_signaled_) {
                freeze_signaled_ = false;
                state_.frozen = false;
                down_since_ms_ = 0;
                readmit_fn = readmit_listener_;
            } else if (!accepted
                       && (code == kCellRegisterRejectedStaleEpoch
                           || code == kCellRegisterRejectedIncompatible
                           || code == kCellRegisterRejectedCredential)
                       && !freeze_signaled_) {
                freeze_signaled_ = true;
                state_.frozen = true;
                freeze_fn = freeze_listener_;
                freeze_reason = LinkFreezeReason::kAdjudicationRejected;
            }
        }
        if (readmit_fn) {
            readmit_fn();
        }
        if (freeze_fn) {
            freeze_fn(freeze_reason);
        }
        // 967 self-report (batch B reconciliation uplink): after every 961 acceptance,
        // re-send one report per owned assignment (idempotent — the match branch of
        // World's acceptance adjudication table is silent; across a restart window
        // World reconciles from these).
        if (accepted) {
            send_space_reports();
        }
    }

    void handle_assign(const std::uint8_t* data, std::size_t size) {
        // 962 assignment application surface (L101 first assignment slice): the listener
        // fires only when a Space's version advances (World re-pushes the current
        // assignment on every acceptance, so a same-version re-push = idempotent and
        // does not fire); truncated frames are dropped on the best-effort surface.
        // Callback outside the lock (listeners must not re-enter the pump surface).
        std::vector<wire::FieldValue> fields;
        if (!wire::decode_payload(kSpaceAssignId, data, size, fields)
            || fields.size() != 5) {
            return;
        }
        SpaceAssignRecord rec;
        rec.version = static_cast<std::uint64_t>(fields[0].integer);
        rec.management_epoch = static_cast<std::uint64_t>(fields[1].integer);
        rec.space_id = static_cast<std::uint64_t>(fields[2].integer);
        rec.assigned_cell_id = static_cast<std::uint64_t>(fields[3].integer);
        rec.ready = fields[4].integer != 0;
        SpaceAssignListener fn;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            const auto it = applied_assigns_.find(rec.space_id);
            if (it != applied_assigns_.end()) {
                const bool version_advances = rec.version > it->second.version;
                // Release tombstone pass-through (L134 two-cell reclaim confirmation
                // batch): a release keeps the version unchanged (owner=0, D03 design
                // "release keeps the version"), so a same-version ready=0 revocation
                // marker would be swallowed by the version gate — the previous owner
                // would never receive the release notification (the "converges on the
                // next re-claim" note in beginCellRetire never converges when retired
                // or when no eligible candidate exists). Pass through a ready 1→0
                // transition once (the release event); after it lands, this endpoint's
                // ready=0 and later same-version re-pushes are gated again (no replay,
                // no duplicate 969).
                const bool release_tombstone = !rec.ready && it->second.ready;
                if (!version_advances && !release_tombstone) {
                    return;  // re-push / stale push — version does not advance and this is not a
                             // release transition, so do not fire
                }
            }
            applied_assigns_[rec.space_id] = rec;
            fn = assign_listener_;
        }
        if (fn) {
            fn(rec);
        }
        send_space_reports();
    }

    void handle_debug_eval(const std::uint8_t* data, std::size_t size) {
        // 944 request-forwarding acceptance (slice 2): World sends it back over the
        // registration connection; the cell host handles it and replies 945. Truncated
        // frame / no listener = dropped on the best-effort surface (the management
        // surface re-sends on timeout as its adjudication).
        std::vector<wire::FieldValue> fields;
        if (!wire::decode_payload(kDebugEvalRequestId, data, size, fields)
            || fields.size() != 3) {
            return;
        }
        CellDebugEvalRequest req;
        req.eval_id = static_cast<std::uint64_t>(fields[0].integer);
        req.scene_id = static_cast<std::uint64_t>(fields[1].integer);
        req.source = fields[2].text;
        DebugEvalListener fn;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            fn = debug_eval_listener_;
        }
        if (fn) {
            fn(req);
        }
    }

    void handle_module_rollout(const std::uint8_t* data, std::size_t size) {
        std::vector<wire::FieldValue> fields;
        if (!wire::decode_payload(kModuleRolloutRequestId, data, size, fields)
            || fields.size() != 8) {
            return;
        }
        CellModuleRolloutRequest req;
        req.request_id = static_cast<std::uint64_t>(fields[0].integer);
        req.op = static_cast<std::int32_t>(fields[1].integer);
        req.name = fields[2].text;
        req.version = static_cast<std::uint64_t>(fields[3].integer);
        req.deps = fields[4].text;
        req.source = fields[5].text;
        req.observe_ticks = static_cast<std::uint64_t>(fields[6].integer);
        req.fault_threshold = static_cast<std::uint64_t>(fields[7].integer);
        ModuleRolloutListener fn;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            fn = module_rollout_listener_;
        }
        if (fn) {
            fn(req);
        }
    }

    void handle_world_drain(const std::uint8_t* data, std::size_t size) {
        std::vector<wire::FieldValue> fields;
        if (!wire::decode_payload(kWorldDrainRequestId, data, size, fields)
            || fields.size() != 3) {
            return;
        }
        CellWorldDrainRequest req;
        req.request_id = static_cast<std::uint64_t>(fields[0].integer);
        req.op = static_cast<std::int32_t>(fields[1].integer);
        req.deadline_s = fields[2].integer;
        WorldDrainListener fn;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            fn = world_drain_listener_;
        }
        if (fn) {
            fn(req);
        }
    }

    void handle_intent_payload(const std::uint8_t* data, std::size_t size) {
        // Raw 932 internal_envelope payload (slice 2 World→cell intent forwarding):
        // handed as-is to the cell host to unpack and deliver into the kernel.
        // Empty / no listener = dropped on the best-effort surface.
        if (data == nullptr || size == 0) {
            return;
        }
        IntentPayloadListener fn;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            fn = intent_listener_;
        }
        if (fn) {
            fn(std::vector<std::uint8_t>(data, data + size));
        }
    }

    void handle_squad_validation_reply(const std::uint8_t* data, std::size_t size) {
        // 973 eligibility verdict (acceptance-reroute batch): fields mirror
        // contract 973 verbatim; truncated frames / no listener = dropped on the
        // best-effort surface. Callback outside the lock (same discipline as 962).
        std::vector<wire::FieldValue> fields;
        if (!wire::decode_payload(kSquadValidationReplyId, data, size, fields)
            || fields.size() != 5) {
            return;
        }
        SquadValidationReplyRecord rec;
        rec.request_id = static_cast<std::uint64_t>(fields[0].integer);
        rec.accepted = fields[1].integer != 0;
        rec.roster_hash = fields[2].text;
        rec.failed_members = fields[3].text;
        rec.code = static_cast<std::int32_t>(fields[4].integer);
        SquadValidationListener fn;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            fn = squad_validation_listener_;
        }
        if (fn) {
            fn(rec);
        }
    }

    void handle_squad_credential(const std::uint8_t* data, std::size_t size) {
        // 976 per-member credential push-down (acceptance-reroute batch): fields
        // mirror contract 976 verbatim; truncated frames / no listener = dropped
        // on the best-effort surface (the member's enter stays CredentialMissing).
        std::vector<wire::FieldValue> fields;
        if (!wire::decode_payload(kSquadCredentialBundleId, data, size, fields)
            || fields.size() != 11) {
            return;
        }
        SquadCredentialRecord rec;
        rec.request_id = static_cast<std::uint64_t>(fields[0].integer);
        rec.reservation_id = static_cast<std::uint64_t>(fields[1].integer);
        rec.credential_id = static_cast<std::uint64_t>(fields[2].integer);
        rec.player_id = static_cast<std::uint64_t>(fields[3].integer);
        rec.squad_id = static_cast<std::uint64_t>(fields[4].integer);
        rec.instance_id = static_cast<std::uint64_t>(fields[5].integer);
        rec.cell_id = static_cast<std::uint64_t>(fields[6].integer);
        rec.roster_hash = fields[7].text;
        rec.issued_at = static_cast<std::uint64_t>(fields[8].integer);
        rec.expires_at = static_cast<std::uint64_t>(fields[9].integer);
        rec.issuer = fields[10].text;
        SquadCredentialListener fn;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            fn = squad_credential_listener_;
        }
        if (fn) {
            fn(rec);
        }
    }

    void send_space_reports() {
        // 967 per-entry uplink (batch B reconciliation uplink): one frame per owned
        // assignment (owner = this cell and ready) — the generation chain has no
        // duplicate groups, so the entry count equals the frame count. In pump context
        // (inside handle_reply), read a copy outside the lock then send each frame
        // Reliable; link not kUp = skipped on the best-effort surface (re-reported on
        // the next 961 acceptance, idempotent).
        auto* l = manager_ ? manager_->link("world") : nullptr;
        if (l == nullptr || l->state() != link::LinkState::kUp) {
            return;
        }
        std::vector<SpaceAssignRecord> own;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            for (const auto& entry : applied_assigns_) {
                if (entry.second.assigned_cell_id == config_.cell_id
                    && entry.second.ready) {
                    own.push_back(entry.second);
                }
            }
        }
        for (const auto& rec : own) {
            std::vector<wire::FieldValue> f(6);
            f[0].integer = static_cast<std::int64_t>(++next_request_id_);
            f[1].integer = static_cast<std::int64_t>(config_.cell_id);
            f[2].integer = static_cast<std::int64_t>(config_.start_epoch);
            f[3].integer = static_cast<std::int64_t>(rec.space_id);
            f[4].integer = static_cast<std::int64_t>(rec.version);
            f[5].integer = static_cast<std::int64_t>(rec.management_epoch);
            std::vector<std::uint8_t> payload;
            if (!wire::encode_payload(kSpaceReportId, f, payload)) {
                continue;
            }
            l->send(kSpaceReportId, payload.data(), payload.size(),
                    link::SendClass::kReliable);
        }
    }

    void sendDebugEvalResult(const CellDebugEvalResult& result) override {
        auto* l = manager_ ? manager_->link("world") : nullptr;
        if (l == nullptr || result.eval_id == 0
            || l->state() != link::LinkState::kUp) {
            return;  // best-effort (World re-sends on timeout as its adjudication)
        }
        std::vector<wire::FieldValue> f(4);
        f[0].integer = static_cast<std::int64_t>(result.eval_id);
        f[1].integer = result.ok ? 1 : 0;
        f[2].text = result.result;
        f[3].text = result.error;
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kEvalResultId, f, payload)) {
            return;
        }
        l->send(kEvalResultId, payload.data(), payload.size(),
                link::SendClass::kReliable);
    }

    void sendModuleRolloutReply(const CellModuleRolloutReply& reply) override {
        auto* l = manager_ ? manager_->link("world") : nullptr;
        if (l == nullptr || reply.request_id == 0
            || l->state() != link::LinkState::kUp) {
            return;
        }
        std::vector<wire::FieldValue> f(7);
        f[0].integer = static_cast<std::int64_t>(reply.request_id);
        f[1].integer = reply.op;
        f[2].integer = reply.ok ? 1 : 0;
        f[3].integer = reply.state;
        f[4].integer = static_cast<std::int64_t>(reply.window_faults);
        f[5].integer = static_cast<std::int64_t>(reply.module_version);
        f[6].text = reply.detail;
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kRolloutReplyId, f, payload)) {
            return;
        }
        l->send(kRolloutReplyId, payload.data(), payload.size(),
                link::SendClass::kReliable);
    }

    void sendWorldDrainReply(const CellWorldDrainReply& reply) override {
        auto* l = manager_ ? manager_->link("world") : nullptr;
        if (l == nullptr || reply.request_id == 0
            || l->state() != link::LinkState::kUp) {
            return;
        }
        std::vector<wire::FieldValue> f(6);
        f[0].integer = static_cast<std::int64_t>(reply.request_id);
        f[1].integer = reply.op;
        f[2].integer = reply.ok ? 1 : 0;
        f[3].integer = reply.state;
        f[4].integer = static_cast<std::int64_t>(reply.active_instances);
        f[5].text = reply.detail;
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kDrainReplyId, f, payload)) {
            return;
        }
        l->send(kDrainReplyId, payload.data(), payload.size(),
                link::SendClass::kReliable);
    }

    void sendIntentAck(std::uint64_t request_id, std::int32_t code,
                       const std::string& message) override {
        // Deferred intent reply (slice 2 intent-forwarding return path): sent back
        // Reliable to World, whose M1LinkServer forwards it to the gateway via
        // gateway_link(). Link not connected = best-effort (adjudicated by the
        // gateway's pending-reply timeout surface).
        auto* l = manager_ ? manager_->link("world") : nullptr;
        if (l == nullptr || request_id == 0
            || l->state() != link::LinkState::kUp) {
            return;
        }
        std::vector<wire::FieldValue> f(3);
        f[0].integer = static_cast<std::int64_t>(request_id);
        f[1].integer = code;
        f[2].text = message;
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kIntentAckId, f, payload)) {
            return;
        }
        l->send(kIntentAckId, payload.data(), payload.size(),
                link::SendClass::kReliable);
    }

    void sendClientDeliver(std::uint64_t session_id, std::uint32_t gateway_id,
                           const std::vector<std::uint8_t>& payload) override {
        // 939 client_deliver downlink (slice 3 standalone-cell return path): sent back
        // Reliable to World, whose M1LinkServer forwards it to the gateway via
        // gateway_link(). Link not connected / empty frame = silent best-effort.
        auto* l = manager_ ? manager_->link("world") : nullptr;
        if (l == nullptr || payload.empty()
            || l->state() != link::LinkState::kUp) {
            return;
        }
        std::vector<wire::FieldValue> f(3);
        f[0].integer = static_cast<std::int64_t>(session_id);
        f[1].integer = gateway_id;
        f[2].bytes = payload;
        std::vector<std::uint8_t> packed;
        if (!wire::encode_payload(kClientDeliverId, f, packed)) {
            return;
        }
        l->send(kClientDeliverId, packed.data(), packed.size(),
                link::SendClass::kReliable);
    }

    void sendSpaceReclaim(std::uint64_t space_id) override {
        // 969 remote-destruction receipt (L134 two-cell reclaim confirmation batch):
        // after the local remove_space succeeds (scene destroyed), sent back Reliable
        // to World — World uses it to confirm the remote reclaim has taken effect
        // (D14 assertion #4). Link not connected = skipped on the best-effort surface
        // (no dedicated downlink; a missed confirmation is re-sent with a later
        // reclaim). cell_id/start_epoch come from the same source as 960 (the config_
        // self-report surface; World's registration adjudication is the same as 967).
        auto* l = manager_ ? manager_->link("world") : nullptr;
        if (l == nullptr || space_id == 0 || l->state() != link::LinkState::kUp) {
            return;
        }
        std::vector<wire::FieldValue> f(4);
        f[0].integer = static_cast<std::int64_t>(++next_request_id_);
        f[1].integer = static_cast<std::int64_t>(config_.cell_id);
        f[2].integer = static_cast<std::int64_t>(config_.start_epoch);
        f[3].integer = static_cast<std::int64_t>(space_id);
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kSpaceReclaimId, f, payload)) {
            return;
        }
        l->send(kSpaceReclaimId, payload.data(), payload.size(),
                link::SendClass::kReliable);
    }

    std::int32_t reported_drain_state() const {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return reported_drain_state_;
    }

    std::int32_t reported_load() const {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return reported_load_;
    }

    bool reported_ready() const {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return reported_ready_;
    }

    void fire_freeze(LinkFreezeReason reason) {
        // Once per loss period (the host side does not re-handle it); callback outside
        // the lock in pump context.
        freeze_signaled_ = true;
        LinkFreezeListener fn;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            state_.frozen = true;
            fn = freeze_listener_;
        }
        if (fn) {
            fn(reason);
        }
    }

    CellRegisterConfig config_;
    std::unique_ptr<link::RouteTable> route_table_;
    std::unique_ptr<link::LinkManager> manager_;  // lifetime on the host pump thread
    bool up_seen_ = false;
    std::uint64_t last_send_ms_ = 0;  // last successful 960 send instant (heartbeat beat reference)
    std::uint64_t next_request_id_ = 0;  // 0 reserved, monotonic from 1
    std::uint64_t down_since_ms_ = 0;  // lost-link start instant (after having been up; kUp clears it — L101 lost-link slice)
    bool freeze_signaled_ = false;     // lost-link/quarantine freeze already fired (unfreeze follows a 961 re-adjudicated acceptance)
    mutable std::mutex state_mutex_;
    CellRegisterState state_;        // written in pump context / read from any thread
    std::int32_t reported_drain_state_ = 0;  // host writes / pump context reads
    std::int32_t reported_load_ = 0;          // host writes / pump context reads (0 = idle default)
    bool reported_ready_ = true;              // host writes / pump context reads (true = assignable default)
    SpaceAssignListener assign_listener_;            // host wires / pump context reads
    DebugEvalListener debug_eval_listener_;          // host wires / pump context reads
    ModuleRolloutListener module_rollout_listener_;  // host wires / pump context reads
    WorldDrainListener world_drain_listener_;        // host wires / pump context reads
    IntentPayloadListener intent_listener_;          // host wires / pump context reads
    SquadValidationListener squad_validation_listener_;  // host wires / pump context reads
    SquadCredentialListener squad_credential_listener_;  // host wires / pump context reads
    LinkFreezeListener freeze_listener_;             // host wires / pump context reads
    ReadmitListener readmit_listener_;               // host wires / pump context reads
    std::map<std::uint64_t, SpaceAssignRecord> applied_assigns_;  // space → applied view
};

} // namespace

std::uint64_t steady_now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

std::unique_ptr<CellRegisterClient> makeCellRegisterClient(CellRegisterConfig config) {
    return std::make_unique<CellRegisterClientImpl>(std::move(config));
}

#else // _WIN32

std::unique_ptr<CellRegisterClient> makeCellRegisterClient(CellRegisterConfig /*config*/) {
    // The link TCP base is not in the M1 batch (POSIX only) — Windows falls back to a
    // null stub (seam default implementation: start true / pump no-op / counters
    // always zero); consumers need no #if.
    return std::make_unique<CellRegisterClient>();
}

#endif // !_WIN32

} // namespace world_app
