#pragma once

// Internal face of the m1_link_server split unit (LAY-008): full M1LinkServerImpl
// class declaration plus the intent-translation shared face (m1_link_detail). The
// original single-file implementation is split into TUs by responsibility: lifecycle
// and wiring in m1_link_server.cpp; ack/command send face (_send); raw-frame admission
// face (_recv); and 932 intent translation (_wire), each in its own TU. Source-local
// header; not part of the installed surface.

#include "world_app/m1_link_server.hpp"
#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_table.hpp"
#include "apollo/net/linktrace/envelope.hpp"
#include "apollo/net/linktrace/span_emitter.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace world_app {

// world_app domain shared aliases (do not hoist to global scope: ::link is a POSIX
// unistd function name; acceptance_queue.hpp already declares the same trace alias to
// the same target, and duplicate aliases to the same target are legal).
namespace link = apollo::net::link;
namespace trace = apollo::net::trace;
namespace wire = apollo::net::wire;

namespace m1_link_detail {

// contract MsgId -> u16 id (former anonymous-namespace alias consolidated for TU sharing)
using apollo::contract::gen::MsgId;
constexpr std::uint16_t id_of(MsgId id) {
    return static_cast<std::uint16_t>(id);
}

// contract msg id -> legacy type + frame bytes (defined in m1_link_server_wire.cpp)
bool build_legacy_intent(std::uint16_t msg_id, const std::vector<wire::FieldValue>& f,
                         IntentEnvelope& out);

} // namespace m1_link_detail

using m1_link_detail::MsgId;
using m1_link_detail::build_legacy_intent;
using m1_link_detail::id_of;

class M1LinkServerImpl final : public M1LinkServer {
public:
    M1LinkServerImpl(M1LinkConfig config, std::function<void(IntentEnvelope)> on_intent,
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
                         on_squad_capacity_request);

    bool start() override;
    void stop() override;
    void pump(std::uint64_t now_ms) override;
    void on_peer_down(std::function<void(const std::string& peer)> fn) override;
    std::vector<link::LinkSnapshot> snapshot_links() const override;

    void sendIntentAck(std::uint64_t request_id, std::int32_t code,
                       const std::string& message) override;
    void sendEvalResult(const std::string& peer, std::uint64_t eval_id, bool ok,
                        const std::string& result, const std::string& error) override;
    void sendModuleRolloutReply(const std::string& peer, std::uint64_t request_id,
                                std::int32_t op, bool ok, std::int32_t state,
                                std::uint64_t window_faults,
                                std::uint64_t module_version,
                                const std::string& detail) override;
    void sendClientDeliver(std::uint64_t session_id, std::uint32_t gateway_id,
                           const std::vector<std::uint8_t>& payload) override;
    void sendWorldDrainReply(const std::string& peer, std::uint64_t request_id,
                             std::int32_t op, bool ok, std::int32_t state,
                             std::uint64_t active_instances,
                             const std::string& detail) override;
    void sendCellRegisterReply(const std::string& peer, std::uint64_t request_id,
                               bool accepted, std::int32_t code,
                               std::uint64_t management_epoch,
                               std::uint64_t assigned_cell_id,
                               const std::string& detail) override;
    void sendCellRetireReply(const std::string& peer, std::uint64_t request_id,
                             bool accepted, std::int32_t code,
                             std::int64_t management_epoch, std::uint64_t cell_id,
                             const std::string& detail) override;
    void sendSpaceCreateReply(const std::string& peer, std::uint64_t request_id,
                              std::uint64_t space_id, std::uint64_t cell_id,
                              std::int32_t code) override;
    void sendSquadCapacityGrant(const std::string& peer, std::uint64_t request_id,
                                bool granted, const std::string& reservation_id,
                                std::uint64_t expires_at, std::int32_t code) override;
    void sendCellSpaceAssign(const std::string& peer, std::uint64_t assignment_version,
                             std::uint64_t management_epoch, std::uint64_t space_id,
                             std::uint64_t assigned_cell_id, bool ready) override;
    bool sendCellDebugEvalRequest(const std::string& peer,
                                  const DebugEvalRequest& request) override;
    bool sendCellModuleRolloutRequest(const std::string& peer,
                                      const ModuleRolloutRequest& request) override;
    bool sendCellWorldDrainRequest(const std::string& peer,
                                   const WorldDrainRequest& request) override;
    bool sendCellIntentRaw(const std::string& peer,
                           const std::vector<std::uint8_t>& payload) override;

    std::uint16_t listenPort() const override;
    bool gatewayConnected() const override;
    std::uint64_t receivedIntents() const override;
    std::uint64_t rejectedFrames() const override;
    std::uint64_t squadRelayValidationsIn() const override;
    std::uint64_t squadRelayRepliesIn() const override;
    std::uint64_t squadRelayCredentialsIn() const override;
    std::uint64_t squadRelayDrops() const override;

private:
    link::InterServerLink* gateway_link();
    bool load_route_table(link::RouteTable& table);
    void install_dispatching(link::InterServerLink& link);
    void handle_cell_client_deliver_frame(const std::uint8_t* data, std::size_t size);
    void handle_debug_eval_frame(const std::string& peer, const std::uint8_t* data,
                                 std::size_t size);
    void handle_module_rollout_frame(const std::string& peer, const std::uint8_t* data,
                                     std::size_t size);
    void handle_world_drain_frame(const std::string& peer, const std::uint8_t* data,
                                  std::size_t size);
    void handle_cell_register_frame(const std::string& peer, const std::uint8_t* data,
                                    std::size_t size);
    void handle_cell_retire_frame(const std::string& peer, const std::uint8_t* data,
                                  std::size_t size);
    void handle_cell_space_report_frame(const std::string& peer, const std::uint8_t* data,
                                        std::size_t size);
    void handle_cell_space_reclaim_done_frame(const std::string& peer,
                                              const std::uint8_t* data, std::size_t size);
    void handle_space_create_frame(const std::string& peer, const std::uint8_t* data,
                                   std::size_t size);
    void handle_squad_capacity_request_frame(const std::string& peer,
                                             const std::uint8_t* data,
                                             std::size_t size);
    // Squad validation relay (04 §4.3 acceptance-reroute batch): 972 from cells
    // records the request_id -> cell peer association and relays verbatim to the
    // configured Base peer; 973/976 from the configured Base peer route back to
    // the requesting cell by the same association. Relay-only face: no
    // adjudication, unknown association / non-configured sender / relay dormant
    // = counted drop.
    void handle_squad_validation_request_frame(const std::string& peer,
                                               const std::uint8_t* data,
                                               std::size_t size);
    void handle_squad_validation_reply_frame(const std::string& peer,
                                             const std::uint8_t* data,
                                             std::size_t size);
    void handle_squad_credential_frame(const std::string& peer,
                                       const std::uint8_t* data,
                                       std::size_t size);
    // Association ledger upkeep: whole-batch reclaim past the retention window
    // (the grant window dominates every wait in the chain; anything older can no
    // longer produce a reply). Throttled sweep, pump context.
    void sweep_squad_relay(std::uint64_t now_ms);
    // Relay send helper: re-encode fields and send Reliable to the named peer.
    // Returns false when the peer is unknown or the link is not up (best-effort
    // relay face).
    bool relay_squad_frame(const std::string& peer, std::uint16_t msg_id,
                           const std::vector<wire::FieldValue>& fields);
    void handle_cell_eval_result_frame(const std::string& peer, const std::uint8_t* data,
                                       std::size_t size);
    void handle_cell_rollout_reply_frame(const std::string& peer, const std::uint8_t* data,
                                         std::size_t size);
    void handle_cell_drain_reply_frame(const std::string& peer, const std::uint8_t* data,
                                       std::size_t size);
    void handle_cell_intent_ack_frame(const std::string& peer, const std::uint8_t* data,
                                      std::size_t size);
    void handle_envelope_frame(const std::string& peer, std::uint16_t /*msg_id*/,
                               const std::uint8_t* data, std::size_t size);
    // Multi-gateway peer routing (L125 case 1): 932 ingress records session/request -> gateway
    // peer by peer self-name; downstream client_deliver and intent acks are forwarded via the
    // owning gateway (single-gateway backstop: gateway_link; multi-gateway with no record =
    // not from a gateway, silent drop face per the old contract).
    void record_intent_peer(std::uint64_t session_id, std::uint64_t request_id,
                            const std::string& peer);
    link::InterServerLink* resolve_gateway_peer(std::uint64_t key, bool by_request);

    M1LinkConfig config_;
    std::function<void(IntentEnvelope)> on_intent_;
    std::function<void(const std::vector<std::uint8_t>&)> on_intent_raw_;
    std::function<void(const std::string&, const DebugEvalRequest&)> on_debug_eval_;
    std::function<void(const std::string&, const ModuleRolloutRequest&)> on_module_rollout_;
    std::function<void(const std::string&, const WorldDrainRequest&)> on_world_drain_;
    std::function<void(const std::string&, const CellRegisterRequest&)> on_cell_register_;
    std::function<void(const std::string&, const CellRetireRequest&)> on_cell_retire_;
    std::function<void(const std::string&, const CellSpaceReport&)> on_cell_space_report_;
    std::function<void(const std::string&, const CellSpaceReclaimDone&)>
        on_cell_space_reclaim_done_;
    std::function<void(const std::string&, const SpaceCreateRequest&)> on_space_create_;
    std::function<void(const std::string&, const CellEvalResult&)> on_cell_eval_result_;
    std::function<void(const std::string&, const CellRolloutReply&)> on_cell_rollout_reply_;
    std::function<void(const std::string&, const CellDrainReply&)> on_cell_drain_reply_;
    std::function<void(const std::string&, const CellIntentAck&)> on_cell_intent_ack_;
    std::function<void(const std::string&, const SquadCapacityRequest&)>
        on_squad_capacity_request_;
    // peer-down forwarding (L101 disconnect-suspect slice): peer self-name -> WorldApp suspect flag
    std::function<void(const std::string&)> on_peer_down_fn_;
    std::unique_ptr<link::RouteTable> route_table_;
    // Atomic shared ownership: start writes on the host thread while pump/pre_tick read on the
    // management pump/kernel thread; roughly 20 send*/listen/gateway accesses race with start/stop.
    // Atomic shared_ptr loads/stores keep manager_ alive via a local copy on the reader side (stop
    // reset cannot dangle) without introducing a recursive shared_mutex (the ddf14375 original
    // guarded only pump/snapshot and missed the other access faces - found in CR review).
    std::atomic<std::shared_ptr<link::LinkManager>> manager_;
    std::atomic<bool> started_{false};
    std::atomic<std::uint64_t> received_{0};
    std::atomic<std::uint64_t> rejected_{0};

    // Multi-gateway peer routing ledger (written by the ingress pump thread, read by the send
    // face on the host thread - mutex bridges the two). Request entries are dropped after the ack
    // (one-shot correlation key); session entries live as long as the session. Clear at capacity
    // to prevent overflow (after a clear, unknown sessions fall back to gateway_link, same as the
    // old single-gateway contract).
    static constexpr std::size_t kPeerMapCap = 1u << 20;
    mutable std::mutex peer_map_mutex_;
    std::unordered_map<std::uint64_t, std::string> request_peer_;
    std::unordered_map<std::uint64_t, std::string> session_peer_;

    // Squad relay association ledger (written and read only in the M1 pump
    // context = single-writer; no lock). request_id -> requesting cell peer +
    // intake instant; retained past the grant window so late 973/976 frames can
    // still route, then reclaimed whole. Capacity-capped like the gateway peer
    // ledger (after a clear, unknown request ids are counted drops).
    struct SquadRelayEntry {
        std::string peer;
        std::uint64_t created_ms = 0;
    };
    static constexpr std::size_t kSquadRelayCap = 4096;
    static constexpr std::uint64_t kSquadRelayRetentionMs = 600000;
    static constexpr std::uint64_t kSquadRelaySweepEveryMs = 30000;
    std::unordered_map<std::uint64_t, SquadRelayEntry> squad_relay_;
    std::uint64_t last_squad_relay_sweep_ms_ = 0;
    // Intake instant source: pump() stamps it before mgr->pump() (the handlers
    // fire inside that call, same thread = same value as the sweep clock).
    std::uint64_t pump_now_ms_ = 0;
    // Relay intake counters (observation face; pump-context writers, relaxed
    // reads from tests/ops).
    std::atomic<std::uint64_t> relay_validations_in_{0};
    std::atomic<std::uint64_t> relay_replies_in_{0};
    std::atomic<std::uint64_t> relay_credentials_in_{0};
    std::atomic<std::uint64_t> relay_drops_{0};
};

} // namespace world_app
