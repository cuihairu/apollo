#include "world_app/m1_link_server.hpp"

#if !defined(_WIN32)

// Real net M1 receiver implementation (M1 upper-layer wiring batch 2b-ii):
// InterServerLink passive endpoint + contract wire unpacking + legacy frame mirroring.
// The mechanism has no internal threads - the pump is driven by the host
// (WorldApp::gameLoop), and both on_intent delivery and sendIntentAck happen on the
// host pump thread (single-writer discipline, ADR-015(a)).
//
// Mirroring discipline: contract 924-928 fields map one-to-one to flat legacy
// Cell*/Combat* fields (fixed by the M1 contract batch); here contract payloads are
// translated back into legacy MessageHeader frames so the execution side
// (handleCellCreateEntity and friends) needs no parsing changes (admission skeleton
// not discarded, ADR-017). The translation face can disappear only when the execution
// side reads contract envelopes directly (nng base replacement close out batch).
//
// Admission discipline: upstream is always 932 internal_envelope envelopes (P3-3
// handover leftover (2): dual admission of bare 924-928 retired - consumer surface
// zeroed, gateway m1_egress always wraps in envelopes, no other senders). Bare
// five-family frames have no handler registered = silently dropped by dispatcher
// no_handler (not admitted, no ack, no disconnect, not counted as handler rejection).

#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/linktrace/envelope.hpp"
#include "apollo/net/linktrace/span_emitter.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"

#include <atomic>
#include <fstream>
#include <memory>
#include <sstream>
#include <utility>
#include "m1_link_server_impl.hpp"

#endif // !_WIN32

namespace world_app {

#if !defined(_WIN32)

M1LinkServerImpl::M1LinkServerImpl(M1LinkConfig config, std::function<void(IntentEnvelope)> on_intent,
                 std::function<void(const std::vector<std::uint8_t>&)> on_intent_raw,
                 std::function<void(const std::string&, const DebugEvalRequest&)> on_debug_eval,
                 std::function<void(const std::string&, const ModuleRolloutRequest&)>
                     on_module_rollout,
                 std::function<void(const std::string&, const WorldDrainRequest&)>
                     on_world_drain,
                 std::function<void(const std::string&, const CellRegisterRequest&)>
                     on_cell_register,
                 std::function<void(const std::string&, const CellRetireRequest&)>
                     on_cell_retire,
                 std::function<void(const std::string&, const CellSpaceReport&)>
                     on_cell_space_report,
                 std::function<void(const std::string&, const CellSpaceReclaimDone&)>
                     on_cell_space_reclaim_done,
                 std::function<void(const std::string&, const SpaceCreateRequest&)>
                     on_space_create,
                 std::function<void(const std::string&, const CellEvalResult&)>
                     on_cell_eval_result,
                 std::function<void(const std::string&, const CellRolloutReply&)>
                     on_cell_rollout_reply,
                 std::function<void(const std::string&, const CellDrainReply&)>
                     on_cell_drain_reply,
                 std::function<void(const std::string&, const CellIntentAck&)>
                     on_cell_intent_ack,
                 std::function<void(const std::string&, const SquadCapacityRequest&)>
                     on_squad_capacity_request)
    : config_(std::move(config))
    , on_intent_(std::move(on_intent))
    , on_intent_raw_(std::move(on_intent_raw))
    , on_debug_eval_(std::move(on_debug_eval))
    , on_module_rollout_(std::move(on_module_rollout))
    , on_world_drain_(std::move(on_world_drain))
    , on_cell_register_(std::move(on_cell_register))
    , on_cell_retire_(std::move(on_cell_retire))
    , on_cell_space_report_(std::move(on_cell_space_report))
    , on_cell_space_reclaim_done_(std::move(on_cell_space_reclaim_done))
    , on_space_create_(std::move(on_space_create))
    , on_cell_eval_result_(std::move(on_cell_eval_result))
    , on_cell_rollout_reply_(std::move(on_cell_rollout_reply))
    , on_cell_drain_reply_(std::move(on_cell_drain_reply))
    , on_cell_intent_ack_(std::move(on_cell_intent_ack))
    , on_squad_capacity_request_(std::move(on_squad_capacity_request)) {}

bool M1LinkServerImpl::start() {
    if (started_.load(std::memory_order_acquire)) {
        return true;
    }
    route_table_ = std::make_unique<link::RouteTable>();
    if (!load_route_table(*route_table_)) {
        route_table_.reset();
        return false;  // make wiring errors visible (empty path/bad JSON = refuse start, no implicit fallback)
    }

    link::LinkManagerConfig mc;
    mc.self_name = "world";
    mc.route_version = link::route_version_from_hash(route_table_->schema_hash());
    mc.compat_route_versions = link::compat_route_versions_from_env();
    mc.authority_epoch = config_.authority_epoch;  // 0 = process self-minted
    auto mgr = std::make_shared<link::LinkManager>(mc);

    link::EndpointConfig ep;
    ep.name = "gateway";  // peer G-1 component name (handshake identity = its Link self_name)
    ep.host = config_.host;
    ep.port = config_.port;
    ep.role = link::EndpointRole::kPassive;
    if (!mgr->add_endpoint(ep)) {
        route_table_.reset();
        return false;
    }

    // Handlers/table/whitelist are installed as each new peer comes up (fan-out face:
    // link object address is stable after the peer_listener callback; reconnect = new
    // link with the same name going through this installation again).
    mgr->set_peer_listener([this](link::InterServerLink& peer) {
        install_dispatching(peer);
    });

    // Peer-down forwarding (L101 disconnect-suspect slice): LinkManager::on_down fires
    // in pump context (host kernel thread). Bad links during handshake have no name and
    // are not accounted for by the framework; every peer name received here matches a
    // registration. The disconnect reason is not passed through the M1 layer (the upper
    // layer only adjudicates suspect vs not; diagnostics use link counters/logs).
    mgr->on_down([this](const std::string& name, link::LinkDownReason reason) {
        (void)reason;
        if (on_peer_down_fn_) {
            on_peer_down_fn_(name);
        }
    });

    // Publish first, then set started (readers see complete wiring after their load).
    manager_.store(mgr, std::memory_order_release);
    started_.store(true, std::memory_order_release);
    return true;
}

void M1LinkServerImpl::stop() {
    started_.store(false, std::memory_order_release);
    manager_.store({}, std::memory_order_release);  // reader-side copies stay alive until destruction
}

void M1LinkServerImpl::pump(std::uint64_t now_ms) {
    pump_now_ms_ = now_ms;  // intake instant for handlers fired by mgr->pump (same thread)
    auto mgr = manager_.load(std::memory_order_acquire);
    if (mgr) {
        mgr->pump(now_ms);
    }
    sweep_squad_relay(now_ms);
}

void M1LinkServerImpl::on_peer_down(std::function<void(const std::string& peer)> fn) {
    on_peer_down_fn_ = std::move(fn);
}

std::vector<link::LinkSnapshot> M1LinkServerImpl::snapshot_links() const {
    auto mgr = manager_.load(std::memory_order_acquire);
    return mgr ? mgr->snapshot_links() : std::vector<link::LinkSnapshot>{};
}

std::uint16_t M1LinkServerImpl::listenPort() const {
    auto mgr = manager_.load(std::memory_order_acquire);
    return mgr ? mgr->endpoint_port("gateway") : 0;
}

bool M1LinkServerImpl::gatewayConnected() const {
    auto* link = const_cast<M1LinkServerImpl*>(this)->gateway_link();
    return link != nullptr && link->state() == link::LinkState::kUp;
}

std::uint64_t M1LinkServerImpl::receivedIntents() const {
    return received_.load(std::memory_order_relaxed);
}

std::uint64_t M1LinkServerImpl::rejectedFrames() const {
    return rejected_.load(std::memory_order_relaxed);
}

std::uint64_t M1LinkServerImpl::squadRelayValidationsIn() const {
    return relay_validations_in_.load(std::memory_order_relaxed);
}

std::uint64_t M1LinkServerImpl::squadRelayRepliesIn() const {
    return relay_replies_in_.load(std::memory_order_relaxed);
}

std::uint64_t M1LinkServerImpl::squadRelayCredentialsIn() const {
    return relay_credentials_in_.load(std::memory_order_relaxed);
}

std::uint64_t M1LinkServerImpl::squadRelayDrops() const {
    return relay_drops_.load(std::memory_order_relaxed);
}

link::InterServerLink* M1LinkServerImpl::gateway_link() {
    auto mgr = manager_.load(std::memory_order_acquire);
    return mgr ? mgr->link("gateway") : nullptr;
}

bool M1LinkServerImpl::load_route_table(link::RouteTable& table) {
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

void M1LinkServerImpl::install_dispatching(link::InterServerLink& link) {
    auto& dispatcher = link.dispatcher();
    dispatcher.set_route_table(route_table_.get());
    dispatcher.allow_domain("internal");  // §11.3 upstream whitelist: intent family admitted
    // 932 internal_envelope is the only upstream admission face (P3-3 handover leftover
    // (2): bare 924-928 dual admission retired - consumer surface zeroed, gateway
    // m1_egress 5bdca27f always wraps envelopes, no other senders). Bare five-family
    // frames have no handler = dispatcher no_handler silently drops them: not admitted,
    // no ack, no disconnect, not counted as handler rejection.
    dispatcher.set_handler(
        id_of(MsgId::internal_envelope),
        // [&link] captures the peer self-name (multi-gateway peer routing record face):
        // reconnect = a new link with the same name reinstalling this handler; &link is
        // always the current link.
        [&link, this](std::uint16_t msg_id, const std::uint8_t* data,
                      std::size_t size) {
            handle_envelope_frame(link.peer_name(), msg_id, data, size);
        });
    // 944 debug_eval_request bare-frame admission (§7.1 attach transport contract face:
    // admin single-entry upstream - eval is not in the intent envelope family and does
    // not use 932; ack 945 is returned asynchronously by eval_id. The sender peer
    // self-name is captured here - reconnect = new link with the same name going through
    // this installation again; acks look up the link by name rather than storing a pointer).
    dispatcher.set_handler(
        id_of(MsgId::debug_eval_request),
        [&link, this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
            handle_debug_eval_frame(link.peer_name(), data, size);
        });
    // 952 module_rollout_request bare-frame admission (P4 code-only update batch):
    // admission runs synchronously on gameThread_ (M1 pump = same thread as host pump) -
    // ModuleRollout contract thread = owning thread, no tick-window queueing needed;
    // the observation window is driven by gameLoop ticks.
    dispatcher.set_handler(
        id_of(MsgId::module_rollout_request),
        [&link, this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
            handle_module_rollout_frame(link.peer_name(), data, size);
        });
    // 956 world_drain_request bare-frame admission (P4 update drain batch): admission
    // runs synchronously on gameThread_ (same thread as launch/gameplay tick) - the drain
    // state machine is single-threaded and lock-free, with a synchronous 957 reply.
    dispatcher.set_handler(
        id_of(MsgId::world_drain_request),
        [&link, this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
            handle_world_drain_frame(link.peer_name(), data, size);
        });
    // 960 cell_register_request bare-frame admission (L101 first registration slice):
    // cell execution processes dial in to register - admission runs synchronously on
    // gameThread_ (registry is single-threaded and lock-free), with a synchronous 961
    // reply; peer self-name = link name (acks/subsequent commands look up the link by name).
    dispatcher.set_handler(
        id_of(MsgId::cell_register_request),
        [&link, this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
            handle_cell_register_frame(link.peer_name(), data, size);
        });
    // 963 cell_retire_request bare-frame admission (L104 scale-down management command face):
    // admission runs synchronously on gameThread_ (registry/allocation pool single-threaded
    // and lock-free), with a synchronous 966 reply.
    dispatcher.set_handler(
        id_of(MsgId::cell_retire_request),
        [&link, this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
            handle_cell_retire_frame(link.peer_name(), data, size);
        });
    // 967 cell_space_report bare-frame admission (disconnect reconciliation batch B):
    // admission adjudicates synchronously on gameThread_ (registry/allocation pool
    // single-writer context); no ack - 962 is the adjudication carrier.
    dispatcher.set_handler(
        id_of(MsgId::cell_space_report),
        [&link, this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
            handle_cell_space_report_frame(link.peer_name(), data, size);
        });
    // 969 cell_space_reclaim_done bare-frame admission (L134 two-cell reclaim confirmation
    // batch): the remote destroy acknowledgement is accounted as confirmation (no dedicated
    // downstream - 962 authoritative full-pool view is the adjudication carrier, same as 967).
    dispatcher.set_handler(
        id_of(MsgId::cell_space_reclaim_done),
        [&link, this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
            handle_cell_space_reclaim_done_frame(link.peer_name(), data, size);
        });
    // 970 space_create_request bare-frame admission (L134 dynamic-create allocation path
    // batch): admission runs synchronously on gameThread_ (allocation pool single-writer
    // context), with a synchronous 971 reply - World mints the space_id, journals row A,
    // assigns ownership to the target cell, and returns the space_id.
    dispatcher.set_handler(
        id_of(MsgId::space_create_request),
        [&link, this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
            handle_space_create_frame(link.peer_name(), data, size);
        });
    // 974 squad_capacity_request bare-frame admission (D11 issuer=Base batch 2): Base
    // dials in to request capacity - admission accounts synchronously on gameThread_
    // (reservation ledger single-writer context), with a synchronous 975 reply (grant or
    // rejection code returned explicitly).
    dispatcher.set_handler(
        id_of(MsgId::squad_capacity_request),
        [&link, this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
            handle_squad_capacity_request_frame(link.peer_name(), data, size);
        });
    // 972/973/976 squad validation relay (04 §4.3 acceptance-reroute batch):
    // cells dial in with 972 (association recorded, relayed to the configured
    // Base peer); the Base squad peer dials in with 973/976 (routed back to the
    // requesting cell by request_id). Relay-only: no adjudication on this face.
    dispatcher.set_handler(
        id_of(MsgId::squad_validation_request),
        [&link, this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
            handle_squad_validation_request_frame(link.peer_name(), data, size);
        });
    dispatcher.set_handler(
        id_of(MsgId::squad_validation_reply),
        [&link, this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
            handle_squad_validation_reply_frame(link.peer_name(), data, size);
        });
    dispatcher.set_handler(
        id_of(MsgId::squad_credential_bundle),
        [&link, this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
            handle_squad_credential_frame(link.peer_name(), data, size);
        });
    // 945/953/957 cell execution-side acks (slice 2 World->cell command forwarding):
    // the cell host sends back over its registered connection; World admits them here,
    // correlates the original fleetctl/admin peer by eval_id/request_id, and returns the
    // ack. Sender peer = cell self-name.
    dispatcher.set_handler(
        id_of(MsgId::debug_eval_result),
        [&link, this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
            handle_cell_eval_result_frame(link.peer_name(), data, size);
        });
    dispatcher.set_handler(
        id_of(MsgId::module_rollout_reply),
        [&link, this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
            handle_cell_rollout_reply_frame(link.peer_name(), data, size);
        });
    dispatcher.set_handler(
        id_of(MsgId::world_drain_reply),
        [&link, this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
            handle_cell_drain_reply_frame(link.peer_name(), data, size);
        });
    // 929 cell_intent_ack (slice 2 intent forwarding return path): the cell host sends
    // back over its registered connection; World admits it here and forwards to gateway
    // via gateway_link().
    dispatcher.set_handler(
        id_of(MsgId::cell_intent_ack),
        [&link, this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
            handle_cell_intent_ack_frame(link.peer_name(), data, size);
        });
    // 939 client_deliver (slice 3 independent cell return path): the cell host sends
    // client frames back over its registered connection; World admits them here and
    // forwards to gateway via gateway_link() (same payload format as sendClientDeliver's
    // direct gateway face).
    dispatcher.set_handler(
        id_of(MsgId::client_deliver),
        [this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
            handle_cell_client_deliver_frame(data, size);
        });
}

std::unique_ptr<M1LinkServer> makeM1LinkServer(
    M1LinkConfig config, std::function<void(IntentEnvelope)> on_intent,
    std::function<void(const std::vector<std::uint8_t>&)> on_intent_raw,
    std::function<void(const std::string&, const DebugEvalRequest&)> on_debug_eval,
    std::function<void(const std::string&, const ModuleRolloutRequest&)>
        on_module_rollout,
    std::function<void(const std::string&, const WorldDrainRequest&)> on_world_drain,
    std::function<void(const std::string&, const CellRegisterRequest&)> on_cell_register,
    std::function<void(const std::string&, const CellRetireRequest&)> on_cell_retire,
    std::function<void(const std::string&, const CellSpaceReport&)>
        on_cell_space_report,
    std::function<void(const std::string&, const CellSpaceReclaimDone&)>
        on_cell_space_reclaim_done,
    std::function<void(const std::string&, const SpaceCreateRequest&)>
        on_space_create,
    std::function<void(const std::string&, const CellEvalResult&)>
        on_cell_eval_result,
    std::function<void(const std::string&, const CellRolloutReply&)>
        on_cell_rollout_reply,
    std::function<void(const std::string&, const CellDrainReply&)>
        on_cell_drain_reply,
    std::function<void(const std::string&, const CellIntentAck&)>
        on_cell_intent_ack,
    std::function<void(const std::string&, const SquadCapacityRequest&)>
        on_squad_capacity_request) {
    return std::make_unique<M1LinkServerImpl>(std::move(config), std::move(on_intent),
                                              std::move(on_intent_raw),
                                              std::move(on_debug_eval),
                                              std::move(on_module_rollout),
                                              std::move(on_world_drain),
                                              std::move(on_cell_register),
                                              std::move(on_cell_retire),
                                              std::move(on_cell_space_report),
                                              std::move(on_cell_space_reclaim_done),
                                              std::move(on_space_create),
                                              std::move(on_cell_eval_result),
                                              std::move(on_cell_rollout_reply),
                                              std::move(on_cell_drain_reply),
                                              std::move(on_cell_intent_ack),
                                              std::move(on_squad_capacity_request));
}

#else // _WIN32

std::unique_ptr<M1LinkServer> makeM1LinkServer(
    M1LinkConfig /*config*/, std::function<void(IntentEnvelope)> /*on_intent*/,
    std::function<void(const std::vector<std::uint8_t>&)> /*on_intent_raw*/,
    std::function<void(const std::string&, const DebugEvalRequest&)> /*on_debug_eval*/,
    std::function<void(const std::string&, const ModuleRolloutRequest&)>
        /*on_module_rollout*/,
    std::function<void(const std::string&, const WorldDrainRequest&)>
        /*on_world_drain*/,
    std::function<void(const std::string&, const CellRegisterRequest&)>
        /*on_cell_register*/,
    std::function<void(const std::string&, const CellRetireRequest&)>
        /*on_cell_retire*/,
    std::function<void(const std::string&, const CellSpaceReport&)>
        /*on_cell_space_report*/,
    std::function<void(const std::string&, const CellSpaceReclaimDone&)>
        /*on_cell_space_reclaim_done*/,
    std::function<void(const std::string&, const SpaceCreateRequest&)>
        /*on_space_create*/,
    std::function<void(const std::string&, const CellEvalResult&)>
        /*on_cell_eval_result*/,
    std::function<void(const std::string&, const CellRolloutReply&)>
        /*on_cell_rollout_reply*/,
    std::function<void(const std::string&, const CellDrainReply&)>
        /*on_cell_drain_reply*/,
    std::function<void(const std::string&, const CellIntentAck&)>
        /*on_cell_intent_ack*/,
    std::function<void(const std::string&, const SquadCapacityRequest&)>
        /*on_squad_capacity_request*/) {
    // The link TCP base is outside the M1 batch (POSIX only) - Windows falls back to a
    // null stub (seam default implementation: start true / pump no-op / replies dropped);
    // the WorldApp wiring face has no #if.
    return std::make_unique<M1LinkServer>();
}

#endif // !_WIN32

} // namespace world_app

