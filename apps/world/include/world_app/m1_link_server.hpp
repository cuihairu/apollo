#pragma once

// net M1 receiving-end seam (M1 upper-layer wiring batch · 2b-ii): the World
// receive face = an InterServerLink passive endpoint (gateway dials in,
// net-abstraction §5.6/§5.7) + contract wire unpacking + intent envelope
// delivery.
//
// Seam discipline matches gateway ingress (host-pump driven, mechanism has zero
// internal threads): the host holds only this interface, pump() is driven by
// the gameLoop tick; the factory closes out the POSIX real implementation /
// Windows fallback null stub, so consumers are never polluted by #if.
//
// Reply correlation (ADR-017 deferred reply upgrade): the acceptance point no
// longer replies immediately — successful acceptance sends no packet; the
// reply goes back as 929 cell_intent_ack keyed by request_id after gameThread_
// consumes the envelope (code 0 = consumed). Hard reject (2101) and not
// accepted (2001) still reply immediately at the acceptance point — these two
// never enter the queue and need no deferral.

#include "world_app/acceptance_queue.hpp"
#include "world_app/squad_reservation_ledger.hpp"
#include "apollo/net/link/link_manager.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace world_app {

// Drain state-machine values and M1 error codes have moved to
// acceptance_queue.hpp (acceptance-face contract vocabulary; post-L98 the
// execution kernel CellApp depends only on that header).

struct M1LinkConfig {
    std::string host = "0.0.0.0";
    std::uint16_t port = 9101;
    // Contract route-table JSON (generated artifact): the table is the source
    // of truth for the Dispatcher whitelist, schema_hash is the source of truth
    // for the handshake route_version. Empty path = assembly failure
    // (start false).
    std::string route_json;
    // Process epoch (§5.7): 0 = the process derives its own (see
    // LinkConfig.authority_epoch). Real processes derive unequal epochs;
    // simulated replacement within one process (e2e) explicitly injects a
    // different epoch here.
    std::uint64_t authority_epoch = 0;
    // Squad validation relay target (04 §4.3 acceptance-reroute batch): the Base
    // squad peer's dial-in self-name. 972 from cells relays to this peer;
    // 973/976 from this peer route back to the requesting cell by request_id.
    // Empty = relay face dormant (972 intake counted and dropped).
    std::string squad_base_peer;
};

// Script debug eval request (contract 944, scripting-lua §7.1 attach
// transport): uplinked from the admin single entry point; scene_id 0 = default
// scene. The result reply 945 is correlated by eval_id (executed at a tick
// boundary, returned asynchronously — not an RPC synchronous face).
struct DebugEvalRequest {
    std::uint64_t eval_id = 0;
    std::uint64_t scene_id = 0;
    std::string source;
};

// Module rollout orchestration request (contract 952, P4 code-only update
// batch): uplinked on the ops control plane; World executes it locally as a
// single-target ModuleRollout (target = this process's runtime, canary = self).
// op: 1=prepare 2=commit 3=rollback 4=status. The reply 953 is correlated by
// request_id (executed synchronously at the acceptance point — the M1 pump runs
// on gameThread_, and the ModuleRollout contract thread = the owning thread;
// the observation window is driven by gameLoop beats, the control plane
// aggregates by status).
struct ModuleRolloutRequest {
    std::uint64_t request_id = 0;
    std::int32_t op = 0;  // 1=prepare 2=commit 3=rollback 4=status
    std::string name;
    std::uint64_t version = 0;
    std::string deps;  // comma-separated dependency names (empty = none)
    std::string source;
    std::uint64_t observe_ticks = 0;
    std::uint64_t fault_threshold = 0;
};

// World drain control request (contract 956, P4 update drain batch): stop
// assigning new instances; existing instances keep serving until settlement
// destroys them. op: 1=begin 2=status. The reply 957 is correlated by
// request_id (executed synchronously at the acceptance point — the M1 pump runs
// on gameThread_, the same thread as launch and gameplay progression).
struct WorldDrainRequest {
    std::uint64_t request_id = 0;
    std::int32_t op = 0;  // 1=begin 2=status
    std::int64_t deadline_s = 0;  // meaningful for begin: force-stop remaining instances not cleared by the deadline
};

// Cell execution process register request (contract 960, L101 registration
// first slice): the cell→World M1 control acceptance face. Declares logical
// ID, startup epoch, control/simulation addresses, capabilities, and
// ready/drain state, and self-proves its startup credential (L109 credential
// face: the credential field — accepted only on a byte-identical match when
// the World-configured registerToken is non-empty; empty = authentication off,
// the same bare-frame convention as 944/952/956). The reply 961 is correlated
// by request_id (executed synchronously at the acceptance point — the M1 pump
// runs on gameThread_, the same thread as drain).
struct CellRegisterRequest {
    std::uint64_t request_id = 0;
    std::uint64_t cell_id = 0;        // logical cell ID (0 = illegal — PID/IP must not serve as identity)
    std::uint64_t start_epoch = 0;    // process startup epoch (0 = illegal; increments on restart)
    std::string host;                 // control/simulation listening address (for World to dial back; this slice only records it)
    std::int32_t port = 0;            // cell listening port (0 = not listening, register only)
    std::int32_t capabilities = 0;    // capability bitmask (0 = undeclared; recorded, not adjudicated)
    std::int64_t compat = 0;          // contract compatibility projection (0 = undeclared; adjudication rejects with code 5)
    std::int32_t load = 0;            // load 0-100 (0 = not reported)
    std::int32_t drain_state = 0;     // drain state: 0=serving 1=draining 2=drained
    bool ready = false;               // ready (a live process is not the same as assignable)
    std::string credential;           // startup credential self-proof (validated when World registerToken is non-empty)
};

// Cell scale-down intent command (contract 963, the management command face of
// L108 cell-level scale-down orchestration): fleetctl→World M1 management face.
// op = 1 begin_retire / 2 cancel_retire; executed synchronously at the
// acceptance point (the M1 pump runs on gameThread_, same as 960); the reply
// 966 is correlated by request_id. The command does not wait for in-flight
// drains — draining converges naturally.
struct CellRetireRequest {
    std::uint64_t request_id = 0;
    std::int32_t op = 0;              // 1=begin_retire 2=cancel_retire
    std::uint64_t cell_id = 0;        // target cell logical_id (0 = illegal)
};

// Cell self-report of applied assignment view (contract 967, disconnect
// reconciliation batch B): cell→World M1 management face, one frame per Space
// after 961 acceptance (generating chain has no duplicate groups). No dedicated
// reply — the 962 whole-pool authoritative assignment view is the adjudication
// carrier; adjudication is synchronous at the acceptance point (M1 pump context
// = the registry table's sole writer).
struct CellSpaceReport {
    std::uint64_t request_id = 0;     // 0 reserved (silently discarded)
    std::uint64_t cell_id = 0;        // reporting party's logical_id
    std::uint64_t start_epoch = 0;    // reporting process's startup epoch (old incarnations discarded)
    std::uint64_t space_id = 0;
    std::uint64_t applied_version = 0;
    std::uint64_t applied_mgmt_epoch = 0;
};

// Cell remote-destroy reply (contract 969, L134 two-cell reclamation
// confirmation batch): sent in reverse by the cell host over its registered
// connection — one frame per Space after remove_space succeeds, driven by the
// 962 ready=0 revocation marker. Accounting is synchronous at the acceptance
// point (M1 pump context = the registry table's sole writer); the World side
// confirms remote reclamation from it (D14 assertion #4). No dedicated
// downlink (the 962 whole-pool authoritative view is the adjudication carrier,
// same convention as 967).
struct CellSpaceReclaimDone {
    std::uint64_t request_id = 0;     // 0 reserved (silently discarded)
    std::uint64_t cell_id = 0;        // replying party's logical_id
    std::uint64_t start_epoch = 0;    // replying process's startup epoch (old incarnations discarded)
    std::uint64_t space_id = 0;
};

// World-side command to dynamically create and assign a temporary Instance
// Space (contract 970, L134 dynamic-create assignment path batch):
// fleetctl→World M1 management face. Not a static-pool assignment — the World
// unilaterally mints the space_id and assigns it to the target cell (write-ahead
// journal A row, then push 962; the cell creates the scene via its existing
// assignment application face); release still goes through the existing 963
// scale-down + 969 reclamation faces. The reply 971 is correlated by
// request_id and carries back the minted space_id (the caller uses it to start
// the subsequent scale-down release). Executed synchronously at the acceptance
// point (the M1 pump runs on gameThread_, same as 963).
struct SpaceCreateRequest {
    std::uint64_t request_id = 0;
    std::uint64_t cell_id = 0;        // target cell logical_id (0 = illegal)
};

// Cell execution-end replies (slice 2 World→cell command forwarding): the cell
// host sends 945/953/957 back over its registered connection; the World's
// M1LinkServer accepts them on that cell connection's dispatcher and invokes
// callbacks (arguments = the reply plus the cell peer's self-reported name;
// WorldApp correlates the original fleetctl/admin peer by eval_id/request_id
// and returns 945/953/957 to it).
struct CellEvalResult {
    std::uint64_t eval_id = 0;
    bool ok = false;
    std::string result;
    std::string error;
};
struct CellRolloutReply {
    std::uint64_t request_id = 0;
    std::int32_t op = 0;
    bool ok = false;
    std::int32_t state = 0;
    std::uint64_t window_faults = 0;
    std::uint64_t module_version = 0;
    std::string detail;
};
struct CellDrainReply {
    std::uint64_t request_id = 0;
    std::int32_t op = 0;
    bool ok = false;
    std::int32_t state = 0;
    std::uint64_t active_instances = 0;
    std::string detail;
};

// Cell execution-end deferred intent reply (929; slice 2 intent forwarding
// return trip): sent in reverse by the cell host over its registered
// connection; accepted here and forwarded to the gateway via gateway_link().
struct CellIntentAck {
    std::uint64_t request_id = 0;
    std::int32_t code = 0;
    std::string message;
};

class M1LinkServer {
public:
    virtual ~M1LinkServer() = default;

    // Assemble and listen (passive bind/listen; false on failure —
    // configuration errors surface loudly during assembly).
    virtual bool start() { return true; }

    // Shut down (before worldHost/legacy server; see WorldApp::stop for G-3
    // ordering).
    virtual void stop() {}

    // Host pump: advance every LinkManager endpoint one beat (accept / link
    // send-receive / reconnect). now_ms = monotonic milliseconds (injected,
    // sharing the gameLoop clock). on_intent delivery occurs within this call.
    virtual void pump(std::uint64_t now_ms) { (void)now_ms; }

    // Deferred reply (929 cell_intent_ack): correlated by request_id. Link down
    // = drop (best-effort face, same pattern as the legacy empty ack; resend
    // adjudication lives in the gateway's pending-reply timeout face).
    virtual void sendIntentAck(std::uint64_t request_id, std::int32_t code,
                               const std::string& message) {
        (void)request_id;
        (void)code;
        (void)message;
    }

    // Eval reply (945 debug_eval_result): peer = the requester's self-reported
    // name (looks up the link by name on fan-out), correlated by eval_id.
    // kReliable (queued on disconnect, back-filled on reconnect); link down =
    // queued for back-fill, peer gone = best-effort face (resend adjudication
    // in the admin timeout face).
    virtual void sendEvalResult(const std::string& peer, std::uint64_t eval_id, bool ok,
                                const std::string& result, const std::string& error) {
        (void)peer;
        (void)eval_id;
        (void)ok;
        (void)result;
        (void)error;
    }

    // Module orchestration reply (953 module_rollout_reply): peer/correlation
    // key same as the eval face. state = raw ModuleRollout::RolloutState value;
    // detail = error line (ok=0) or status summary (status). kReliable same as
    // 945.
    virtual void sendModuleRolloutReply(const std::string& peer, std::uint64_t request_id,
                                        std::int32_t op, bool ok, std::int32_t state,
                                        std::uint64_t window_faults,
                                        std::uint64_t module_version,
                                        const std::string& detail) {
        (void)peer;
        (void)request_id;
        (void)op;
        (void)ok;
        (void)state;
        (void)window_faults;
        (void)module_version;
        (void)detail;
    }

    // World drain reply (957 world_drain_reply): peer/correlation key same as
    // the 953 face. state: 0=serving 1=draining 2=drained; active_instances =
    // active instance binding count; detail = status summary (drained includes
    // the force-stop result; ok=0 gives the rejection reason). kReliable same
    // as 945.
    virtual void sendWorldDrainReply(const std::string& peer, std::uint64_t request_id,
                                     std::int32_t op, bool ok, std::int32_t state,
                                     std::uint64_t active_instances,
                                     const std::string& detail) {
        (void)peer;
        (void)request_id;
        (void)op;
        (void)ok;
        (void)state;
        (void)active_instances;
        (void)detail;
    }

    // Cell register reply (961 cell_register_reply): peer/correlation key same
    // as the 957 face. code = kCellRegister* (acceptance_queue.hpp contract
    // vocabulary); accepted = registration accepted (idempotent refresh and
    // new-epoch replacement both true; old epochs/illegal rejected);
    // management_epoch = World management epoch carried back; assigned_cell_id
    // = confirmed cell ID (echoed verbatim in this slice). kReliable same as
    // 945.
    virtual void sendCellRegisterReply(const std::string& peer, std::uint64_t request_id,
                                       bool accepted, std::int32_t code,
                                       std::uint64_t management_epoch,
                                       std::uint64_t assigned_cell_id,
                                       const std::string& detail) {
        (void)peer;
        (void)request_id;
        (void)accepted;
        (void)code;
        (void)management_epoch;
        (void)assigned_cell_id;
        (void)detail;
    }

    // Cell scale-down intent reply (966 cell_retire_reply): peer/correlation
    // key same as the 961 face. code = kCellRetire* (acceptance_queue.hpp
    // contract vocabulary); accepted = intent set/withdrawn; management_epoch =
    // management epoch at acceptance, carried back; cell_id = confirmed target
    // echoed verbatim. kReliable same as 945.
    virtual void sendCellRetireReply(const std::string& peer, std::uint64_t request_id,
                                     bool accepted, std::int32_t code,
                                     std::int64_t management_epoch,
                                     std::uint64_t cell_id,
                                     const std::string& detail) {
        (void)peer;
        (void)request_id;
        (void)accepted;
        (void)code;
        (void)management_epoch;
        (void)cell_id;
        (void)detail;
    }

    // Dynamic-create assignment reply (971 space_create_reply, L134
    // dynamic-create assignment path batch): peer/correlation key same as the
    // 966 face. code 0 = space_id minted and assigned to the target cell
    // (carried back after the journal A row is durable — the caller starts the
    // subsequent 963 scale-down release from it); non-zero = rejection reason,
    // with space_id 0 (nothing minted, nothing assigned). kReliable same as
    // 945.
    virtual void sendSpaceCreateReply(const std::string& peer, std::uint64_t request_id,
                                      std::uint64_t space_id, std::uint64_t cell_id,
                                      std::int32_t code) {
        (void)peer;
        (void)request_id;
        (void)space_id;
        (void)cell_id;
        (void)code;
    }

    // Space assignment push (962 cell_space_assign, L101 assignment face first
    // slice): peer = cell self-reported name; assignment_version = that
    // Space's current version (first assignment = 1, rebalancing follows L108).
    // kReliable same as 945.
    virtual void sendCellSpaceAssign(const std::string& peer, std::uint64_t assignment_version,
                                     std::uint64_t management_epoch, std::uint64_t space_id,
                                     std::uint64_t assigned_cell_id, bool ready) {
        (void)peer;
        (void)assignment_version;
        (void)management_epoch;
        (void)space_id;
        (void)assigned_cell_id;
        (void)ready;
    }

    // Squad capacity reply (975 squad_capacity_grant, D11 issuer=Base batch 2):
    // peer = Base's self-reported name on dial-in; request_id correlates to
    // 974; granted = code == 0 (0=reserved 1=no capacity 2=instance unknown
    // 3=draining); reservation_id/expires_at only meaningful when granted.
    // kReliable same as 945.
    virtual void sendSquadCapacityGrant(const std::string& peer,
                                        std::uint64_t request_id, bool granted,
                                        const std::string& reservation_id,
                                        std::uint64_t expires_at,
                                        std::int32_t code) {
        (void)peer;
        (void)request_id;
        (void)granted;
        (void)reservation_id;
        (void)expires_at;
        (void)code;
    }

    // World→cell management command request forwarding (slice 2 L104): the
    // 944/952/956 received by the management side are no longer called directly
    // through the embedded kernel; instead they forward toward the execution
    // end — sending the matching request frame in reverse over the M1
    // connection the cell dialed in on (peer = cell self-reported name; the
    // World side finds the link via manager_->link(peer); unknown peer =
    // best-effort face, returns false). The cell end accepts it over
    // CellRegisterClient's registration connection and replies 945/953/957.
    // kReliable same as 962.
    // Returns true = the request frame has entered that cell link's send queue
    // (no guarantee of delivery/acceptance).
    virtual bool sendCellDebugEvalRequest(const std::string& peer,
                                          const DebugEvalRequest& request) {
        (void)peer;
        (void)request;
        return false;
    }
    virtual bool sendCellModuleRolloutRequest(const std::string& peer,
                                              const ModuleRolloutRequest& request) {
        (void)peer;
        (void)request;
        return false;
    }
    virtual bool sendCellWorldDrainRequest(const std::string& peer,
                                           const WorldDrainRequest& request) {
        (void)peer;
        (void)request;
        return false;
    }

    // Slice 2 intent-family forwarding (World→cell): forward the gateway's raw
    // packed 932 internal_envelope payload in reverse to the cell over the
    // registration connection (the cell end unpacks and delivers it). Verbatim
    // forwarding avoids distortion from legacy↔contract re-encoding in both
    // directions; returns true = entered the send queue (Reliable, no delivery
    // guarantee).
    virtual bool sendCellIntentRaw(const std::string& peer,
                                   const std::vector<std::uint8_t>& payload) {
        (void)peer;
        (void)payload;
        return false;
    }

    // Client frame downlink (939 client_deliver, P2 real downlink): session_id
    // = the target client session (the gateway routes delivery by it);
    // gateway_id = the gateway identity this World knows (0 = unspecified —
    // the single-link batch default; the multi-gateway batch echoes it from
    // the routing snapshot); payload = the full client wire frame
    // (MessageHeader + body), delivered verbatim by the gateway without
    // interpretation. kReliable (queued on disconnect, back-filled on
    // reconnect); link down = queued for back-fill.
    virtual void sendClientDeliver(std::uint64_t session_id, std::uint32_t gateway_id,
                                   const std::vector<std::uint8_t>& payload) {
        (void)session_id;
        (void)gateway_id;
        (void)payload;
    }

    // Peer disconnect notification (L101 disconnect ambiguity slice): the
    // peer's self-reported name is relayed via LinkManager::on_down (a bad link
    // during handshake has no name and produces no ledger entry — the framework
    // does not call back). Triggered in pump context = the host pump thread
    // (in WorldApp that is the kernel thread). Default is a no-op (the Null
    // implementation has no links).
    virtual void on_peer_down(std::function<void(const std::string& peer)> fn) {
        (void)fn;
    }

    virtual std::uint16_t listenPort() const { return 0; }
    virtual bool gatewayConnected() const { return false; }

    // Observation face (one port shared by tests/ops; counters mirror the
    // dispatcher/link contract).
    virtual std::uint64_t receivedIntents() const { return 0; }
    virtual std::uint64_t rejectedFrames() const { return 0; }

    // Squad relay intake observation (04 §4.3 acceptance-reroute batch):
    // accepted frames per direction and counted drops (relay dormant / unknown
    // request association / non-configured sender / capacity clear).
    virtual std::uint64_t squadRelayValidationsIn() const { return 0; }
    virtual std::uint64_t squadRelayRepliesIn() const { return 0; }
    virtual std::uint64_t squadRelayCredentialsIn() const { return 0; }
    virtual std::uint64_t squadRelayDrops() const { return 0; }

    // Per-link snapshot (DASH-1 dashboard read-only query face): the real
    // implementation proxies LinkManager; empty implementations (Null/Windows)
    // return an empty table.
    virtual std::vector<apollo::net::link::LinkSnapshot> snapshot_links() const {
        return {};
    }
};

// Factory: listens on config.host:config.port, loads the contract route table
// from config.route_json (schema_hash → handshake route_version); unpacked
// intent envelopes are delivered to the host via on_intent (synchronous call
// on the pump thread = host pump thread). Bare frames of 944
// debug_eval_request / 952 module_rollout_request / 956 world_drain_request /
// 960 cell_register_request / 963 cell_retire_request / 967 cell_space_report
// / 969 cell_space_reclaim_done / 970 space_create_request / 974
// squad_capacity_request are delivered respectively via on_debug_eval /
// on_module_rollout / on_world_drain / on_cell_register / on_cell_retire /
// on_cell_space_report / on_cell_space_reclaim_done / on_space_create /
// on_squad_capacity_request
// (arguments = request + sender peer's self-reported name; replies go back to
// the link by that name).
std::unique_ptr<M1LinkServer> makeM1LinkServer(
    M1LinkConfig config, std::function<void(IntentEnvelope)> on_intent,
    std::function<void(const std::vector<std::uint8_t>&)> on_intent_raw = {},
    std::function<void(const std::string&, const DebugEvalRequest&)> on_debug_eval = {},
    std::function<void(const std::string&, const ModuleRolloutRequest&)>
        on_module_rollout = {},
    std::function<void(const std::string&, const WorldDrainRequest&)>
        on_world_drain = {},
    std::function<void(const std::string&, const CellRegisterRequest&)>
        on_cell_register = {},
    std::function<void(const std::string&, const CellRetireRequest&)>
        on_cell_retire = {},
    std::function<void(const std::string&, const CellSpaceReport&)>
        on_cell_space_report = {},
    std::function<void(const std::string&, const CellSpaceReclaimDone&)>
        on_cell_space_reclaim_done = {},
    std::function<void(const std::string&, const SpaceCreateRequest&)>
        on_space_create = {},
    std::function<void(const std::string&, const CellEvalResult&)>
        on_cell_eval_result = {},
    std::function<void(const std::string&, const CellRolloutReply&)>
        on_cell_rollout_reply = {},
    std::function<void(const std::string&, const CellDrainReply&)>
        on_cell_drain_reply = {},
    std::function<void(const std::string&, const CellIntentAck&)>
        on_cell_intent_ack = {},
    std::function<void(const std::string&, const SquadCapacityRequest&)>
        on_squad_capacity_request = {});

// 932 internal_envelope raw payload → IntentEnvelope (legacy frame) unpack.
// Lets the cell execution end (CellRegisterClient intent listening) reuse the
// World-side unpacking logic instead of duplicating the legacy↔contract mapping
// in both directions. false = payload truncated/not an intent family.
bool decodeEnvelopeIntent(const std::vector<std::uint8_t>& payload,
                          IntentEnvelope& out);

// 932 envelope routing-hint extraction (multi-cell batch): unpacks the
// cell_id/space_id fields so the World management side can route simulation
// input by space ownership. Unpack failure = no hints present (0/0) — routing
// falls back to the first ready cell without affecting intent forwarding
// itself (forwarding still sends the original 932 verbatim).
void decodeEnvelopeRoutingHints(const std::vector<std::uint8_t>& payload,
                                std::uint64_t& space_id, std::uint64_t& cell_id);

} // namespace world_app
