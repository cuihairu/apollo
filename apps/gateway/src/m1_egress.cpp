#include "gateway/m1_egress.hpp"
#include "gateway/self_name.hpp"

#if !defined(_WIN32)

// Gateway M1 egress, real implementation (M1 upper-layer wiring batch · 2b-iii):
// InterServerLink active endpoint + legacy world frame → contract wire
// translation + pending ack correlation. The mechanism has zero internal threads
// — link send/receive, translation and correlation reclamation all advance
// within a single host pump beat; forwardIntent is only for the off-pump
// caller face to enqueue into the mutex-protected inbox (reachable from both
// the admission thread and the heartbeat thread).
//
// Translation discipline (mutually inverse with the cell receive-side
// build_legacy_intent): contract 924-928 field order = contract table order;
// the two header fields are always request_id (ack correlation key, assigned
// starting at 1 — 0 = legacy no-ack sentinel) + session_id (source session
// passed through).

#include "apollo/core/log/log_manager.h"
#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/linktrace/envelope.hpp"
#include "apollo/net/linktrace/span_emitter.hpp"
#include "apollo/net/linktrace/trace_sampler.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"

#include <atomic>
#include <chrono>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <utility>
#include <vector>

#endif // !_WIN32

namespace gateway {

#if !defined(_WIN32)



namespace {

namespace link = apollo::net::link;
namespace trace = apollo::net::trace;
namespace wire = apollo::net::wire;

using apollo::contract::gen::MsgId;

constexpr std::uint16_t id_of(MsgId id) {
    return static_cast<std::uint16_t>(id);
}

// World intent ack codes: 2001 = "simulation not hosted" (routing-type rejection
// — no available cell to take it). Aligned with
// apps/world/include/world_app/acceptance_queue.hpp kIntentAckInternal;
// 2101 backpressure does not count as route invalidation (non-routing cause).
constexpr std::int32_t kWorldNotHostedAck = 2001;

// Library-face log outlet: cat=gateway_m1_egress (§5.1 cat= retrieval key)
apollo::core::log::Logger& m1log() {
    return *apollo::core::log::global_log_manager().createLogger("gateway_m1_egress");
}

// Head sampler (logging.md §5.1: the ingress process rules once, downstream
// does not re-sample). Assembly priority: configure-time
// -DAPOLLO_TRACE_SAMPLE_RATE=<N> (production config constant, pinned at
// compile time over env) > APOLLO_TRACE_SAMPLE_RATE env (dev override) >
// default 1/10⁴ constant
trace::HeadSampler& head_sampler() {
#if defined(APOLLO_TRACE_SAMPLE_RATE_CONST)
    static trace::HeadSampler sampler{APOLLO_TRACE_SAMPLE_RATE_CONST};
#else
    static trace::HeadSampler sampler{trace::sample_rate_from_env()};
#endif
    return sampler;
}

// legacy message type → contract intent id (whitelist; 0 = not on the M1 forwarding face).
std::uint16_t contract_id_for(apollo::protocol::MessageType type) {
    using MT = apollo::protocol::MessageType;
    switch (type) {
        case MT::CELL_CREATE_ENTITY: return id_of(MsgId::cell_create_entity);
        case MT::CELL_DESTROY_ENTITY: return id_of(MsgId::cell_destroy_entity);
        case MT::CELL_ENTITY_MOVE: return id_of(MsgId::cell_entity_move);
        case MT::CELL_CROSS_BORDER: return id_of(MsgId::cell_cross_border);
        case MT::COMBAT_SKILL_CAST: return id_of(MsgId::cell_skill_cast);
        // Party and squad-instance family (P2 real link): sessionId is passed
        // through via the header (the protocol frame header session_id is the
        // source session, present before the admission face boxes the frame).
        case MT::PARTY_CREATE_REQUEST: return id_of(MsgId::party_create_intent);
        case MT::PARTY_JOIN_REQUEST: return id_of(MsgId::party_join_intent);
        case MT::PARTY_LEAVE_REQUEST: return id_of(MsgId::party_leave_intent);
        case MT::SQUAD_LAUNCH: return id_of(MsgId::squad_launch_intent);
        case MT::SQUAD_ENTER: return id_of(MsgId::squad_enter_intent);
        case MT::SQUAD_START: return id_of(MsgId::squad_start_intent);
        case MT::SQUAD_KILL: return id_of(MsgId::squad_kill_intent);
        default: return 0;
    }
}

// Inbox item: the raw world frame boxed by the admission thread (translation
// deferred to the pump beat; the link has a single writer).
// enqueued_ms = enqueue time (gateway span timing origin — admission → send).
// space_id/cell_id = routing hints (multi-cell batch; 0 = absent) — an
// admission-face snapshot, frozen at enqueue (routing facts are as of enqueue
// time and are not rewritten by later pump beats).
// cell_host/cell_port = M1 direct endpoint of the owning cell (L122; empty/0 =
// absent — egress uses the World forwarding fallback face), same freeze
// discipline.
struct InboxItem {
    std::uint64_t session_id;
    std::uint16_t contract_id;
    std::vector<std::uint8_t> frame;
    std::uint64_t enqueued_ms = 0;
    std::uint64_t space_id = 0;
    std::uint64_t cell_id = 0;
    std::string cell_host;
    std::uint16_t cell_port = 0;
};

class M1EgressImpl final : public M1Egress {
public:
    explicit M1EgressImpl(M1EgressConfig config)
        : config_(std::move(config))
        // The request-number base embeds a gateway identity domain (multi-gateway:
        // two gateways each starting from 1 would collide on World request
        // correlation keys — acks route by a single key, so uniqueness across
        // gateways is required; single-gateway base 1 stays compatible).
        , next_request_id_(gateway_id_base(config_.gateway_id)) {}

    bool start() override {
        if (started_.load(std::memory_order_acquire)) {
            return true;
        }
        route_table_ = std::make_unique<link::RouteTable>();
        if (!load_route_table(*route_table_)) {
            route_table_.reset();
            return false;  // surface assembly errors (empty path/bad JSON = degraded egress, no throw)
        }

        link::LinkManagerConfig mc;
        // Endpoint name for the peer cell assembly (handshake identity = this
        // gateway process's unique self_name — distinguishes the peer key when
        // multiple gateways share the face; gateway_self_name keeps the old
        // default for single-gateway setups).
        mc.self_name = gateway_self_name(config_.gateway_id);
        mc.route_version = link::route_version_from_hash(route_table_->schema_hash());
        mc.compat_route_versions = link::compat_route_versions_from_env();
        manager_ = std::make_unique<link::LinkManager>(mc);

        link::EndpointConfig ep;
        ep.name = "world";
        ep.host = config_.host;
        ep.port = config_.port;
        ep.role = link::EndpointRole::kActive;
        if (!manager_->add_endpoint(ep)) {
            manager_.reset();
            route_table_.reset();
            return false;
        }

        // The link object exists as soon as add_endpoint runs and stays stable
        // across reconnects — handlers/table/whitelist are installed once and
        // not reinstalled on reconnect.
        install_dispatching(*manager_->link(ep.name));

        // Sent-but-unacknowledged requests have unknown outcomes and must not be
        // auto-replayed across World process generations. The link clears old
        // generations' reliable traffic; pending entries are kept until timeout
        // for observability and business recovery. Not-yet-sent frames stay in
        // the bounded inbox and are delivered in original admission order after
        // the handshake succeeds.
        started_.store(true, std::memory_order_release);
        return true;
    }

    void setClientDeliver(ClientDeliverFn fn) override {
        client_deliver_ = std::move(fn);
    }

    void setRouteInvalidate(RouteInvalidateFn fn) override {
        on_route_invalidate_ = std::move(fn);
    }

    void stop() override {
        started_.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(inbox_mutex_);
            inbox_.clear();
        }
        retry_queue_.clear();  // no retries on shutdown (original requests no longer have pending accounting; callers converge by timeout)
        route_health_.clear();
        manager_.reset();  // the link is torn down with the manager's destruction
        route_table_.reset();
    }

    void pump(std::uint64_t now_ms) override {
        if (!manager_) {
            return;
        }
        manager_->pump(now_ms);
        // Per-item readiness gate (L122 multi-endpoint): each intent waits on
        // its own target link (the World forwarding link or the owning cell's
        // direct link) — ready ones are sent in the current beat, unready ones
        // stay boxed/queued for reordering, and one link not being up never
        // blocks delivery for the other endpoints.
        process_due_retries(now_ms);  // older intents go first (approximate order preservation)
        drain_inbox(now_ms);
        sweep_timeouts(now_ms);
    }

    bool forwardIntent(std::uint64_t session_id,
                       const std::vector<std::uint8_t>& legacy_frame,
                       std::uint64_t space_id, std::uint64_t cell_id,
                       const std::string& cell_host,
                       std::uint16_t cell_port) override {
        if (!started_.load(std::memory_order_acquire)) {
            return false;
        }
        // Validate the frame header only on the calling thread (five-family
        // whitelist filter; truncated frames/non-intent families drop
        // immediately); body translation waits for the pump beat — parseHeader is
        // pure read and thread-safe.
        if (legacy_frame.size() < sizeof(apollo::protocol::MessageHeader)) {
            ++unforwardable_;
            return false;
        }
        const auto header = apollo::protocol::MessageCodec::parseHeader(legacy_frame);
        const auto type = static_cast<apollo::protocol::MessageType>(header.type);
        const auto contract_id = contract_id_for(type);
        if (contract_id == 0) {
            ++unforwardable_;
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(inbox_mutex_);
            if (inbox_.size() >= config_.inbox_cap) {
                ++unforwardable_;  // drop when the box is full: same as the legacy dead-link observation face
                return false;
            }
            inbox_.push_back(InboxItem{session_id, contract_id, legacy_frame,
                                       trace::now_ms(), space_id, cell_id,
                                       cell_host, cell_port});
        }
        return true;
    }

    bool worldConnected() const override {
        auto* link = const_cast<M1EgressImpl*>(this)->gateway_link();
        return link != nullptr && link->state() == link::LinkState::kUp;
    }

    std::uint64_t sentIntents() const override {
        return sent_.load(std::memory_order_relaxed);
    }

    std::uint64_t ackedIntents() const override {
        return acked_.load(std::memory_order_relaxed);
    }

    std::uint64_t failedAcks() const override {
        return failed_.load(std::memory_order_relaxed);
    }

    std::uint64_t timedOutIntents() const override {
        return timed_out_.load(std::memory_order_relaxed);
    }

    std::uint64_t unforwardableFrames() const override {
        return unforwardable_.load(std::memory_order_relaxed);
    }

    std::uint64_t droppedSends() const override {
        return dropped_.load(std::memory_order_relaxed);
    }

    std::uint64_t retriedIntents() const override {
        return retried_.load(std::memory_order_relaxed);
    }

    std::uint64_t redirectLimitHits() const override {
        return redirect_limit_hits_.load(std::memory_order_relaxed);
    }

    std::uint64_t directCellIntents() const override {
        return direct_cell_.load(std::memory_order_relaxed);
    }

    std::uint64_t deliveredClients() const override {
        return deliver_count_.load(std::memory_order_relaxed);
    }

    std::uint64_t undeliverableClients() const override {
        return undeliverable_.load(std::memory_order_relaxed);
    }

    std::size_t pendingAcks() const override {
        return pending_.size();
    }

private:
    // Send outcomes (L122 per-endpoint readiness gate): kSent handed to the link;
    // kRequeue target link not ready (dialing/backoff window) — boxed/queued for
    // the next beat, neither dropped nor lost; kDrop unrecoverable (translation
    // failure/backpressure/endpoint not assembled), counted as dropped.
    enum class SendOutcome { kSent, kRequeue, kDrop };

    link::InterServerLink* gateway_link() {
        return manager_ ? manager_->link("world") : nullptr;
    }

    // Target link (L122 gateway→cell direct): with an owning-cell endpoint =
    // the M1 face that connects directly to that cell (an active endpoint is
    // created on first sight, named by host:port — a changed address gives a
    // changed link name; reconnects keep the name, and the link object is stable
    // across reconnects); without an endpoint = the World forwarding link (the
    // existing fallback face when no endpoint is declared or an old one was not
    // reported). Installed once (same discipline as the world endpoint).
    link::InterServerLink* target_link(const InboxItem& item) {
        if (manager_ == nullptr) {
            return nullptr;
        }
        if (item.cell_host.empty() || item.cell_port == 0) {
            return gateway_link();
        }
        const std::string name = "cell-" + item.cell_host + ":"
                                + std::to_string(item.cell_port);
        if (manager_->link(name) == nullptr) {
            link::EndpointConfig ep;
            ep.name = name;
            ep.host = item.cell_host;
            ep.port = item.cell_port;
            ep.role = link::EndpointRole::kActive;
            if (!manager_->add_endpoint(ep)) {
                ++dropped_;  // assembly failure (same name already exists/bad config) = silent face
                return nullptr;
            }
            install_dispatching(*manager_->link(name));
        }
        return manager_->link(name);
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

    void install_dispatching(link::InterServerLink& link) {
        auto& dispatcher = link.dispatcher();
        dispatcher.set_route_table(route_table_.get());
        dispatcher.allow_domain("internal");  // Gate the 929 ack / 939 downstream family in (same domain)
        dispatcher.set_handler(id_of(MsgId::cell_intent_ack),
                               [this](std::uint16_t, const std::uint8_t* data,
                                      std::size_t size) {
                                   handle_ack(data, size);
                               });
        // Client frame downstream (P2 real downstream): 939 carries the client's
        // full wire frame back to the gateway and is delivered by session_id;
        // when gateway_id is non-zero and does not match this gateway, the frame
        // is dropped undelivered (cross-delivery guard for multi-gateway —
        // always 0 in this single-gateway batch; the field face is reserved for
        // a multi-gateway batch).
        dispatcher.set_handler(id_of(MsgId::client_deliver),
                               [this](std::uint16_t, const std::uint8_t* data,
                                      std::size_t size) {
                                   handle_client_deliver(data, size);
                               });
    }

    void handle_client_deliver(const std::uint8_t* data, std::size_t size) {
        std::vector<wire::FieldValue> fields;
        if (!wire::decode_payload(id_of(MsgId::client_deliver), data, size, fields) ||
            fields.size() < 3) {
            ++undeliverable_;
            return;
        }
        const auto session_id = static_cast<std::uint64_t>(fields[0].integer);
        const auto gateway_id = static_cast<std::uint32_t>(fields[1].integer);
        auto payload = fields[2].bytes;
        if (session_id == 0 || payload.empty() || payload.size() <
                sizeof(apollo::protocol::MessageHeader)) {
            ++undeliverable_;  // drop truncated/empty deliveries
            return;
        }
        // Identity check: this gateway's identity configured (non-zero) and a
        // mismatched echo = cross-delivery, dropped undelivered; identity not
        // configured (0, default for this single-gateway batch) or an echoed 0
        // (World did not specify) both pass.
        if (config_.gateway_id != 0 && gateway_id != 0 &&
            gateway_id != config_.gateway_id) {
            ++undeliverable_;
            m1log().warning("client_deliver gateway mismatch: got "
                            + std::to_string(gateway_id) + " own "
                            + std::to_string(config_.gateway_id) + " session "
                            + std::to_string(session_id));
            return;
        }
        deliver_count_.fetch_add(1, std::memory_order_relaxed);
        if (client_deliver_) {
            client_deliver_(session_id, gateway_id, payload);
        }
    }

    // Transparent retry due beat (final L122 batch): the delay window gives
    // World/cell a chance to become ready; due items go through the same
    // translation/send path as new intents (new request_id, new pending
    // accounting). Target link not ready (dialing/backoff window) = left in the
    // queue unchanged for the next beat; cannot send (backpressure/teardown) =
    // final drop (dropped count, inside translate_and_send). Due items are
    // extracted wholesale before processing (in-process requeue refill cannot
    // share a beat with iteration — push_back reallocation would invalidate
    // outstanding iterators).
    void process_due_retries(std::uint64_t now_ms) {
        std::vector<RetryItem> due;
        std::vector<RetryItem> deferred;
        for (auto& entry : retry_queue_) {
            if (now_ms >= entry.retry_at_ms) {
                due.push_back(std::move(entry));
            } else {
                deferred.push_back(std::move(entry));  // not yet due (due times out of order)
            }
        }
        retry_queue_ = std::move(deferred);
        std::vector<RetryItem> requeue;
        for (auto& entry : due) {
            InboxItem item = std::move(entry.item);
            try {
                if (translate_and_send(item, now_ms, /*is_retry=*/true)
                    == SendOutcome::kRequeue) {
                    // target link not ready: left queued, retried unchanged next beat (no drop, no window extension)
                    requeue.push_back(RetryItem{now_ms, std::move(item)});
                }
            } catch (const std::exception&) {
                ++unforwardable_;
            } catch (...) {
                ++unforwardable_;
            }
        }
        for (auto& entry : requeue) {
            retry_queue_.push_back(std::move(entry));
        }
    }

    void drain_inbox(std::uint64_t now_ms) {
        std::vector<InboxItem> items;
        {
            std::lock_guard<std::mutex> lock(inbox_mutex_);
            items = std::move(inbox_);
            inbox_.clear();
        }
        std::vector<InboxItem> requeue;
        for (auto& item : items) {
            // The pump thread advances body translation: the admission face only
            // filters headers; decoding the body of a truncated client frame
            // throws (length check) — the drop count does not propagate and does
            // not terminate the host pump thread.
            try {
                if (translate_and_send(item, now_ms)
                    == SendOutcome::kRequeue) {
                    // target link not ready (L122 per-item readiness gate): left boxed for the next beat
                    requeue.push_back(std::move(item));
                }
            } catch (const std::exception&) {
                ++unforwardable_;
            } catch (...) {
                ++unforwardable_;
            }
        }
        if (!requeue.empty()) {
            // Unready items are refilled at the box head (preserving admission
            // order: items not sent this round still precede later enqueued items)
            std::lock_guard<std::mutex> lock(inbox_mutex_);
            inbox_.insert(inbox_.begin(), std::make_move_iterator(requeue.begin()),
                           std::make_move_iterator(requeue.end()));
        }
    }

    // legacy frame → contract fields (order = contract table order, mutually
    // inverse with the WorldApp-side build_legacy_intent); an invalid body throws
    // (caught and dropped by drain_inbox) — the admission face already filtered
    // the header, so this is the backstop.
    // is_retry = transparent retry send (new pending entry flagged retried, no
    // further attempts).
    // Returns SendOutcome (see enum note): kSent / kRequeue (target link not
    // ready, boxed) / kDrop (unrecoverable, counted as dropped).
    SendOutcome translate_and_send(const InboxItem& item, std::uint64_t now_ms,
                                   bool is_retry = false) {
        auto& frame = item.frame;
        if (frame.size() < sizeof(apollo::protocol::MessageHeader)) {
            ++unforwardable_;  // truncated frame: body slice out of bounds, rechecked on the pump side (no correlation key consumed)
            return SendOutcome::kDrop;
        }
        // Target-link readiness gate first (L122 per-item readiness gate): check
        // readiness before building the payload — request_id correlation keys
        // are assigned only to frames actually sent (boxed/queued unready frames
        // consume no key; on re-delivery keys are reassigned by current-beat
        // sequence so key order matches arrival order).
        auto* link = target_link(item);
        if (link == nullptr) {
            ++dropped_;  // endpoint not assembled (same name already exists/bad config) = silent face
            return SendOutcome::kDrop;
        }
        if (link->state() != link::LinkState::kUp) {
            return SendOutcome::kRequeue;  // dialing/backoff window: boxed for the next beat
        }
        const auto request_id = next_request_id_++;

        const auto body = std::vector<std::uint8_t>(
            frame.begin() + sizeof(apollo::protocol::MessageHeader), frame.end());

        std::vector<wire::FieldValue> fields;
        switch (item.contract_id) {
            case id_of(MsgId::cell_create_entity): {
                const auto msg = apollo::protocol::MessageCodec::decodeBody<
                    apollo::protocol::CellCreateEntity>(body);
                fields.resize(8);
                fields[2].integer = static_cast<std::int64_t>(msg.entityId);
                fields[3].integer = static_cast<std::int64_t>(
                    static_cast<std::uint8_t>(msg.entityType));
                fields[4].integer = static_cast<std::int64_t>(msg.spaceId);
                fields[5].real = msg.position.x;
                fields[6].real = msg.position.y;
                fields[7].real = msg.position.z;
                break;
            }
            case id_of(MsgId::cell_destroy_entity): {
                const auto msg = apollo::protocol::MessageCodec::decodeBody<
                    apollo::protocol::CellDestroyEntity>(body);
                fields.resize(3);
                fields[2].integer = static_cast<std::int64_t>(msg.entityId);
                break;
            }
            case id_of(MsgId::cell_entity_move): {
                const auto msg = apollo::protocol::MessageCodec::decodeBody<
                    apollo::protocol::CellEntityMove>(body);
                fields.resize(9);
                fields[2].integer = static_cast<std::int64_t>(msg.entityId);
                fields[3].real = msg.oldPos.x;
                fields[4].real = msg.oldPos.y;
                fields[5].real = msg.oldPos.z;
                fields[6].real = msg.newPos.x;
                fields[7].real = msg.newPos.y;
                fields[8].real = msg.newPos.z;
                break;
            }
            case id_of(MsgId::cell_cross_border): {
                const auto msg = apollo::protocol::MessageCodec::decodeBody<
                    apollo::protocol::CellCrossBorder>(body);
                fields.resize(8);
                fields[2].integer = static_cast<std::int64_t>(msg.entityId);
                fields[3].integer = static_cast<std::int64_t>(msg.fromSpace);
                fields[4].integer = static_cast<std::int64_t>(msg.toSpace);
                fields[5].real = msg.position.x;
                fields[6].real = msg.position.y;
                fields[7].real = msg.position.z;
                break;
            }
            case id_of(MsgId::cell_skill_cast): {
                const auto msg = apollo::protocol::MessageCodec::decodeBody<
                    apollo::protocol::CombatSkillCast>(body);
                fields.resize(11);
                fields[2].integer = static_cast<std::int64_t>(msg.casterId);
                fields[3].integer = static_cast<std::int64_t>(msg.targetId);
                fields[4].integer = static_cast<std::int64_t>(msg.skillId);
                fields[5].real = msg.casterPos.x;
                fields[6].real = msg.casterPos.y;
                fields[7].real = msg.casterPos.z;
                fields[8].real = msg.targetPos.x;
                fields[9].real = msg.targetPos.y;
                fields[10].real = msg.targetPos.z;
                break;
            }
            // Party and squad-instance family (P2 real link): field order =
            // contract table order; the two header fields (request_id/session_id)
            // are filled uniformly after the switch.
            case id_of(MsgId::party_create_intent): {
                fields.resize(2);  // empty body: header only
                break;
            }
            case id_of(MsgId::party_join_intent): {
                const auto msg = apollo::protocol::MessageCodec::decodeBody<
                    apollo::protocol::PartyJoinRequest>(body);
                fields.resize(3);
                fields[2].integer = static_cast<std::int64_t>(msg.partyId);
                break;
            }
            case id_of(MsgId::party_leave_intent): {
                const auto msg = apollo::protocol::MessageCodec::decodeBody<
                    apollo::protocol::PartyLeaveRequest>(body);
                fields.resize(3);
                fields[2].integer = static_cast<std::int64_t>(msg.partyId);
                break;
            }
            case id_of(MsgId::squad_launch_intent): {
                const auto msg = apollo::protocol::MessageCodec::decodeBody<
                    apollo::protocol::SquadLaunch>(body);
                fields.resize(4);
                fields[2].integer = static_cast<std::int64_t>(msg.partyId);
                fields[3].integer = static_cast<std::int64_t>(msg.mapId);
                break;
            }
            case id_of(MsgId::squad_enter_intent): {
                const auto msg = apollo::protocol::MessageCodec::decodeBody<
                    apollo::protocol::SquadEnter>(body);
                fields.resize(3);
                fields[2].integer = static_cast<std::int64_t>(msg.partyId);
                break;
            }
            case id_of(MsgId::squad_start_intent): {
                const auto msg = apollo::protocol::MessageCodec::decodeBody<
                    apollo::protocol::SquadStart>(body);
                fields.resize(3);
                fields[2].integer = static_cast<std::int64_t>(msg.partyId);
                break;
            }
            case id_of(MsgId::squad_kill_intent): {
                const auto msg = apollo::protocol::MessageCodec::decodeBody<
                    apollo::protocol::SquadKill>(body);
                fields.resize(4);
                fields[2].integer = static_cast<std::int64_t>(msg.partyId);
                fields[3].integer = static_cast<std::int64_t>(msg.monsterEntityId);
                break;
            }
            default:
                ++unforwardable_;
                return SendOutcome::kDrop;
        }

        // Two header fields: request_id (ack correlation key) + session_id (source session passed through)
        fields[0].integer = static_cast<std::int64_t>(request_id);
        fields[1].integer = static_cast<std::int64_t>(item.session_id);

        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(item.contract_id, fields, payload)) {
            ++unforwardable_;  // body translation failure (decodeBody does not throw but the byte face may be misaligned)
            return SendOutcome::kDrop;
        }

        // Trace subset (P3-3 semantic-layer batch): intents always ride 932
        // internal_envelope — trace fields always present (ids always propagate,
        // unsampled spans emit no line); head sampling is decided in this
        // process (chain root), downstream propagates by flag without
        // re-sampling. The sender's span id is always generated into the
        // envelope parent slot — the WorldApp span hangs off it (gateway span
        // records are emitted only on sampling hits).
        trace::HeadSampler& sampler = head_sampler();
        trace::EnvelopeFields env;
        env.message_type = trace::EnvelopeKind::EntityMethodCall;
        env.request_id = request_id;
        env.source_app = "gateway";
        env.target_app = "world";
        env.trace.trace_id = trace::generate_trace_id();
        env.trace.parent_span_id = trace::generate_span_id();
        env.trace.sampled = sampler.should_sample();
        env.payload = wire::append_envelope(item.contract_id, payload);
        // Routing hints (multi-cell batch): the admission-face snapshot of the
        // current cell/space goes into the envelope — the World management face
        // routes simulation input to the current cell by space ownership, without
        // going through the directory or a World manager proxy per item.
        // 0 = absent (single-cell batch/unresolved route), World falls back to
        // first-ready.
        env.cell_id = item.cell_id;
        env.space_id = item.space_id;

        std::vector<std::uint8_t> packed;
        if (!trace::pack_envelope(env, packed)) {
            ++unforwardable_;  // envelope assembly failure = contract-face mismatch (should not happen normally)
            return SendOutcome::kDrop;
        }

        // Reliable: intents are not lossy; queued while the link is down,
        // delivered exactly once on reconnect.
        // (InterServerLink::send wraps its own u16-id envelope — pass the raw
        // payload, do not wrap another layer.)
        const auto code = link->send(id_of(MsgId::internal_envelope), packed.data(),
                                     packed.size(), link::SendClass::kReliable);
        if (code != link::SendCode::kAccepted) {
            ++dropped_;  // backpressure/rejection: same as the legacy dead-link observation face, dropped without retry
            return SendOutcome::kDrop;
        }
        if (!item.cell_host.empty() && item.cell_port != 0) {
            ++direct_cell_;  // sent over the L122 direct link to the owning cell (observation face)
        }
        // First-send entries keep the original frame (payload source for the 2001
        // transparent retry); retry entries are not retried again and do not keep
        // the frame (pending lifetime is capped by the ack-timeout sweep, frame
        // capacity is bounded along with the inbox cap).
        // The route identity freezes with the entry (D08 #4 limit key), and the
        // send also refreshes the session route accounting: a hint differing from
        // the existing account = the host re-resolved the route → budget reset;
        // same route keeps accumulating.
        auto& health = route_health_[item.session_id];
        if (health.space_id != item.space_id || health.cell_id != item.cell_id ||
            health.cell_host != item.cell_host ||
            health.cell_port != item.cell_port) {
            health = RouteHealth{item.space_id, item.cell_id, item.cell_host,
                                 item.cell_port, 0, now_ms};
        } else {
            health.last_ms = now_ms;
        }
        if (is_retry) {
            pending_.emplace(request_id,
                             Pending{item.session_id, now_ms, {}, true, item.space_id,
                                     item.cell_id, item.cell_host, item.cell_port});
            ++retried_;
        } else {
            pending_.emplace(request_id,
                             Pending{item.session_id, now_ms, item, false, item.space_id,
                                     item.cell_id, item.cell_host, item.cell_port});
        }
        ++sent_;

        // gateway span (root; admission → send, paired view — dropped intents
        // have no cell-side segment, so slow-link localization looks only at
        // the forwarded face)
        if (env.trace.sampled) {
            trace::SpanRecord span;
            span.name = "gateway_intent_forward";
            span.ctx = env.trace;
            span.ctx.parent_span_id = trace::SpanId{};  // root
            span.span_id = env.trace.parent_span_id;    // sender id is this span
            span.start_ms = item.enqueued_ms;
            span.end_ms = trace::now_ms();
            trace::emit_span(span);
        }
        return SendOutcome::kSent;
    }

    void handle_ack(const std::uint8_t* data, std::size_t size) {
        std::vector<wire::FieldValue> fields;
        if (!wire::decode_payload(id_of(MsgId::cell_intent_ack), data, size, fields) ||
            fields.size() < 2) {
            return;
        }
        const auto request_id = static_cast<std::uint64_t>(fields[0].integer);
        const auto code = static_cast<std::int32_t>(fields[1].integer);
        auto it = pending_.find(request_id);
        if (it == pending_.end()) {
            // late ack after the timeout sweep / unknown correlation key — no
            // outstanding account to settle, logged at debug on the observation face
            m1log().debug("WorldApp intent ack without pending entry: request_id="
                          + std::to_string(request_id));
            return;
        }
        if (code == 0) {
            // Route proven usable (D08 #4): clear the session's limit accounting
            // (a late ack landing on a new route does not clear the old
            // accounting — identity mismatch keeps the count).
            const auto health_it = route_health_.find(it->second.session_id);
            if (health_it != route_health_.end() &&
                health_it->second.space_id == it->second.space_id &&
                health_it->second.cell_id == it->second.cell_id &&
                health_it->second.cell_host == it->second.cell_host &&
                health_it->second.cell_port == it->second.cell_port) {
                route_health_.erase(health_it);
            }
            pending_.erase(it);
            ++acked_;
            return;
        }
        const auto session_id = it->second.session_id;
        const auto retried = it->second.retried;
        ++failed_;
        m1log().warning("WorldApp intent rejected by remote: request_id="
                        + std::to_string(request_id) + " code="
                        + std::to_string(code));
        // Routing-type rejection (2001 = World "simulation not hosted", aligned
        // with acceptance_queue.hpp kIntentAckInternal): invalidate the session
        // route cache so the next intent re-resolves via ensureRouteSnapshot —
        // stale late cell/space hints cannot keep hitting due to cache residue.
        // Backpressure (2101)/other non-zero codes do not invalidate (non-routing causes).
        if (code == kWorldNotHostedAck && on_route_invalidate_) {
            on_route_invalidate_(session_id);
        }
        // Session-level redirect limit (D08 #4): consecutive 2001 count on the
        // same route identity (including retry acks — a retry is itself a
        // redirect); once the cap is reached no more transparent retries, but
        // every 2001 still invalidates the cache as usual (the host falls back
        // to the directory for re-resolution). 0 = unlimited (legacy semantics).
        bool retry_allowed = false;
        if (code == kWorldNotHostedAck) {
            auto& health = route_health_[session_id];
            if (health.space_id != it->second.space_id ||
                health.cell_id != it->second.cell_id ||
                health.cell_host != it->second.cell_host ||
                health.cell_port != it->second.cell_port) {
                // Account identity does not match this item (the account was
                // reset on a route change or rebuilt after reclamation) —
                // rebuild the account from this item's route before counting.
                health = RouteHealth{it->second.space_id, it->second.cell_id,
                                     it->second.cell_host, it->second.cell_port,
                                     0, trace::now_ms()};
            }
            ++health.rejects;
            health.last_ms = trace::now_ms();
            if (!retried && config_.intent_retry_enabled) {
                retry_allowed = config_.max_redirects_per_route == 0 ||
                                health.rejects <= config_.max_redirects_per_route;
                if (!retry_allowed) {
                    ++redirect_limit_hits_;
                    m1log().info("WorldApp redirect limit reached: session="
                                 + std::to_string(session_id) + " rejects="
                                 + std::to_string(health.rejects) + " on route "
                                 + std::to_string(health.space_id) + "/"
                                 + std::to_string(health.cell_id));
                }
            }
        }
        // Transparent retry of a rejected intent once (final L122 batch ·
        // user ruled "one transparent retry inside the gateway"): 2001 is a
        // routing-type rejection (no cell currently able to serve, usually
        // transient — cell registration/re-registration window); the gateway
        // delays and re-sends the same intent once within the link, without
        // rewriting the protocol or exposing a client-visible synchronous face
        // (the requester converges by its existing timeout). Already retried /
        // retry disabled / session limit hit / retry queue full = final failure
        // (failed_ already counted, no further attempts).
        if (code == kWorldNotHostedAck && retry_allowed) {
            if (retry_queue_.size() < config_.inbox_cap) {
                retry_queue_.push_back(
                    RetryItem{trace::now_ms() + config_.intent_retry_delay_ms,
                              std::move(it->second.item)});
            } else {
                m1log().warning("WorldApp intent retry skipped (retry queue full): "
                                "request_id=" + std::to_string(request_id));
            }
        }
        pending_.erase(it);
    }

    void sweep_timeouts(std::uint64_t now_ms) {
        for (auto it = pending_.begin(); it != pending_.end();) {
            if (now_ms - it->second.sent_at_ms >= config_.ack_timeout_ms) {
                m1log().warning("WorldApp intent ack timeout: request_id="
                                + std::to_string(it->first) + " session="
                                + std::to_string(it->second.session_id));
                it = pending_.erase(it);
                ++timed_out_;
            } else {
                ++it;
            }
        }
        // Limit-account reclamation (D08 #4): session death has no notification
        // face, so the egress side bounds account size with an idle window —
        // cleared when idle over 4×ack_timeout (route change/successful ack
        // already resets, so reclaiming stale accounts only costs one budget
        // after long idleness; an acceptable degradation). age is saturated
        // against underflow (last_ms comes from trace::now_ms() at ack handling
        // time, which within the same pump beat can be later than the now
        // argument — unsigned subtraction would wrap to a huge value and
        // misjudge a freshly touched live account as stale for reclamation;
        // common under slow ASan beats: the limit budget is silently zeroed and
        // the redirect loop never converges).
        const std::uint64_t health_idle_ms = 4 * config_.ack_timeout_ms;
        for (auto it = route_health_.begin(); it != route_health_.end();) {
            const auto age = it->second.last_ms > now_ms
                                 ? 0
                                 : now_ms - it->second.last_ms;
            if (age > health_idle_ms) {
                it = route_health_.erase(it);
            } else {
                ++it;
            }
        }
    }

    struct Pending {
        std::uint64_t session_id;
        std::uint64_t sent_at_ms;
        InboxItem item;   // first-send payload (source for 2001 transparent retry; retry entries carry an empty frame + retried)
        bool retried;     // already retried (no further attempts)
        // Route identity frozen (D08 #4 limit key, same discipline as admission
        // enqueue): the routing-hint quadruple used for this send — 2001 counts
        // go into the session's route account by this identity (hint change =
        // the host re-resolved the route = budget reset).
        std::uint64_t space_id = 0;
        std::uint64_t cell_id = 0;
        std::string cell_host;
        std::uint16_t cell_port = 0;
    };

    // Transparent retry due item (final L122 batch): retry_at_ms = due beat
    // (delay window); item = original frame + routing hints (frozen at enqueue
    // time).
    struct RetryItem {
        std::uint64_t retry_at_ms;
        InboxItem item;
    };

    M1EgressConfig config_;
    std::unique_ptr<link::RouteTable> route_table_;
    std::unique_ptr<link::LinkManager> manager_;

    std::mutex inbox_mutex_;               // forwardIntent (admission/heartbeat threads) ↔ pump beat
    std::vector<InboxItem> inbox_;

    std::vector<RetryItem> retry_queue_;   // transparent retry due queue (pump-thread exclusive, like pending_)
    std::unordered_map<std::uint64_t, Pending> pending_;  // pump-thread exclusive
    std::uint64_t next_request_id_ = 1;    // gateway identity-domain base (set by ctor from gateway_id); 0 = legacy no-ack sentinel, never assigned

    // D08 #4 redirect limit accounting (pump-thread exclusive, like pending_):
    // consecutive 2001 count for a session on the same route identity (the
    // space/cell/direct-endpoint quadruple, frozen at admission). Host
    // re-resolution to a new route (hint change) or code 0 proving the route
    // usable → account reset; session death has no notification face — stale
    // accounts idle over 4×ack_timeout are reclaimed in sweep_timeouts (bounded
    // re-entry resumes accounting).
    struct RouteHealth {
        std::uint64_t space_id = 0;
        std::uint64_t cell_id = 0;
        std::string cell_host;
        std::uint16_t cell_port = 0;
        std::uint32_t rejects = 0;
        std::uint64_t last_ms = 0;
    };
    std::unordered_map<std::uint64_t, RouteHealth> route_health_;

    ClientDeliverFn client_deliver_;       // pump-thread callback (939 downstream outlet)
    RouteInvalidateFn on_route_invalidate_;  // pump-thread callback (2001 route-invalidation outlet)

    std::atomic<bool> started_{false};
    std::atomic<std::uint64_t> sent_{0};
    std::atomic<std::uint64_t> acked_{0};
    std::atomic<std::uint64_t> failed_{0};
    std::atomic<std::uint64_t> timed_out_{0};
    std::atomic<std::uint64_t> unforwardable_{0};
    std::atomic<std::uint64_t> dropped_{0};
    std::atomic<std::uint64_t> retried_{0};
    std::atomic<std::uint64_t> redirect_limit_hits_{0};  // D08 #4 limit hit (no more retries)
    std::atomic<std::uint64_t> direct_cell_{0};  // sent over the L122 direct link to the owning cell
    std::atomic<std::uint64_t> deliver_count_{0};
    std::atomic<std::uint64_t> undeliverable_{0};
};

} // namespace

std::unique_ptr<M1Egress> makeM1Egress(M1EgressConfig config) {
    return std::make_unique<M1EgressImpl>(std::move(config));
}

#else // _WIN32

std::unique_ptr<M1Egress> makeM1Egress(M1EgressConfig /*config*/) {
    // The link TCP base stays out of the M1 batch (POSIX only) — Windows gets
    // an empty shell (forwardIntent always false, world forwarding dropped),
    // no #if in the calling face.
    return std::make_unique<M1Egress>();
}

#endif // !_WIN32

} // namespace gateway
