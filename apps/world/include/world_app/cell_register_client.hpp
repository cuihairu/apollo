#pragma once

// cell-side registration client (L101 registration sub-slice): the cell process
// actively dials the owning World's M1 acceptance surface, sending 960
// cell_register_request and recording the 961 cell_register_reply; after 961
// acceptance it reports each of its own ownership entries upward with 967
// cell_space_report (batch B reconciliation upstream surface -- the World
// reconciles from it after an amnesiac restart; steady-state re-reporting is
// idempotent).
//
// Boundary against M1LinkServer: M1LinkServer is the passive accepting end
// (other processes dial in), while this class is the active client (cell→World
// registration in a single direction) -- the LinkManagers of the two seams are
// not shared; on the World side, the peer's advertised name on the link
// (cell-<cell_id>) is recorded into the registry and 961 is answered by name
// (batch circled acceptance surface). Adjudication lives only on the acceptance
// surface: this class records the code verbatim (1/2/3/4, the acceptance_queue
// contract vocabulary), re-adjudicating nothing and never creating a retry
// storm.
//
// Seam discipline is the same as M1LinkServer (host pump driven, mechanism with
// zero internal threads): pump() is driven by the host gameLoop tick; the
// threading contract = start/stop/pump belong to the host's single thread
// (pre-tick hook context), state()/setReportedDrainState from any thread
// (ledger guarded by mutex). The POSIX real implementation / Windows null stub
// fallback is closed out by the factory, so consumers are not polluted by #if.
//
// Lifecycle (registration is idempotent, resends are harmless): each link kUp
// transition (first connect and reconnect after break) sends one 960 -- a
// re-registration with the same epoch is adjudicated by the acceptance surface
// as an idempotent refresh (code 2), a new epoch replaces it (code 1), and an
// older epoch is rejected (code 3), all surfaced verbatim to the host. Heartbeat
// liveness / re-registration windows are landed (heartbeat_ms periodically
// resends 960 = last-heard refresh + retry on lost replies; the World-side
// cellExpiryMs window removes entries). The link-loss policy is landed (L101
// link-loss slice): a link down beyond link_grace_ms or a received code 3
// triggers the freeze listener (host stops simulation and closes the gate);
// unfreezing only follows a 961 re-review acceptance -- link recovery alone
// never unfreezes.

#include "apollo/net/link/link_manager.hpp"
#include "world_app/squad_wire_records.hpp"
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>

namespace world_app {

struct CellRegisterConfig {
    // World M1 acceptance address; empty host / port 0 = no registration
    // (default single-machine manager shape).
    std::string world_host;
    std::uint16_t world_port = 0;
    // Logical cell ID (must be non-zero when registration is on; PID/IP are not
    // identities -- restart keeps the same ID and changes the epoch).
    std::uint64_t cell_id = 0;
    // Advertised listen address/port (for the World to call back; this batch's
    // acceptance surface only records it and never calls back).
    std::string advertise_host;
    std::uint16_t advertise_port = 0;
    // Process startup epoch (0 = self-mint: steady milliseconds at construction
    // time -- CLOCK_MONOTONIC is monotonic on the same machine, always increases
    // across restarts, which is what makes "an older epoch cannot override a
    // newer one" adjudication hold).
    std::uint64_t start_epoch = 0;
    // Contract route table JSON (empty path = assembly failure surfaces
    // explicitly, no implicit fallback).
    std::string route_json;
    // Periodic heartbeat interval in milliseconds (heartbeat batch): while the
    // link is up, resend 960 once per interval (idempotently refreshing the
    // World-side last-heard, doubling as the retry for a lost 961 reply).
    // 0 = off (single send on the kUp transition only -- registration is
    // idempotent, resends are harmless).
    std::uint64_t heartbeat_ms = 5000;
    // Link-loss grace window in milliseconds (L101 link-loss policy slice): a
    // control link down beyond the window triggers the freeze listener once
    // (host stops simulation and closes the gate -- §4 grace-period freeze);
    // 0 = never freeze. The default 15000 tolerates 3 heartbeat beats (default
    // heartbeat 5000) and is shorter than the World expiry window of 30000 --
    // the cell self-freezes first and the World removes it afterwards (freeze
    // precedes deregistration so the old end cannot keep writing after removal).
    std::uint64_t link_grace_ms = 15000;
    // Handshake epoch (§5.7; 0 = process self-mints).
    std::uint64_t authority_epoch = 0;
    // Declared contract compat projection (960 version/compatibility batch):
    // 0 = default to this process's contract_compat_projection(). Non-zero =
    // an explicitly declared value (the e2e fault-injection seam follows the
    // same convention as authority_epoch). The World accepts only if the
    // declared value falls within "this process's projection ∪
    // config.compatWhitelist" (L109 compatibility-range whitelist surface);
    // mismatch/undeclared rejects with 961 code 5.
    std::int64_t declared_compat = 0;
    // Declared capability bits (capacity declaration adjudication, L134 real
    // multi-cell allocation batch): carried in 960; the World-side capability_fit
    // adjudicates claim eligibility by "this value covers every bit of each
    // space's needs in assignSpaces" -- deterministic space assignment (e.g.
    // 501 needs 0x1 → cell 21, 503 needs 0x2 → cell 22) relies on it and not on
    // first-ready ordering. 0 = undeclared (current semantics: claim only
    // Spaces with needs=0; first-ready wins exclusively in multi-cell mode).
    // Same source as WorldAppConfig.declaredCapabilities, passed through by
    // host assembly.
    std::int32_t capabilities = 0;
    // Startup credential attestation (L109 authenticated-credential surface):
    // the deployer injects APOLLO_REGISTER_TOKEN into the process environment
    // shared by World and cell (machined fork+execvp or a same-source startup
    // script pass-through); the cell reads it at startup and reports it with
    // 960 -- accepted only if it matches the World's registerToken byte for
    // byte when that config is non-empty. Empty = authentication off (when the
    // World has no token configured any credential value is fine; a non-empty
    // config with this field empty = reject with 961 code 6).
    std::string credential;
};

// Assignment record (962 cell_space_assign application surface): the listener
// fires only once per version advance (dedup lives on the client -- the World
// re-pushes the current assignment on every acceptance/heartbeat, so an
// unchanged version is idempotent). management_epoch comes back with the 962
// frame -- the 967 self-report (batch B reconciliation upstream surface)
// forwards it verbatim, for World-side observation (adjudication follows the
// version).
struct SpaceAssignRecord {
    std::uint64_t space_id = 0;
    std::uint64_t version = 0;
    std::uint64_t management_epoch = 0;
    std::uint64_t assigned_cell_id = 0;
    bool ready = false;
};
using SpaceAssignListener = std::function<void(const SpaceAssignRecord&)>;

// Management command listeners (slice 2, L104 World→cell command forwarding):
// the World sends 944 debug_eval_request / 952 module_rollout_request / 956
// world_drain_request in reverse over the registration connection; this class
// accepts them on the registration connection's dispatcher and forwards them to
// the cell host (synchronous callback outside the pump-context lock, same
// discipline as 962 -- must not re-enter pump/state). The cell host handles each
// request and replies 945/953/957 (sent in reverse over this connection to the
// World's M1 endpoint).
struct CellDebugEvalRequest {
    std::uint64_t eval_id = 0;
    std::uint64_t scene_id = 0;
    std::string source;
};
struct CellModuleRolloutRequest {
    std::uint64_t request_id = 0;
    std::int32_t op = 0;
    std::string name;
    std::uint64_t version = 0;
    std::string deps;
    std::string source;
    std::uint64_t observe_ticks = 0;
    std::uint64_t fault_threshold = 0;
};
struct CellWorldDrainRequest {
    std::uint64_t request_id = 0;
    std::int32_t op = 0;
    std::int64_t deadline_s = 0;
};

// Management command replies (cell→World, sent in reverse over the
// registration connection; the World correlates them by eval_id/request_id back
// to the original fleetctl/admin peer and returns 945/953/957).
struct CellDebugEvalResult {
    std::uint64_t eval_id = 0;
    bool ok = false;
    std::string result;
    std::string error;
};
struct CellModuleRolloutReply {
    std::uint64_t request_id = 0;
    std::int32_t op = 0;
    bool ok = false;
    std::int32_t state = 0;
    std::uint64_t window_faults = 0;
    std::uint64_t module_version = 0;
    std::string detail;
};
struct CellWorldDrainReply {
    std::uint64_t request_id = 0;
    std::int32_t op = 0;
    bool ok = false;
    std::int32_t state = 0;
    std::uint64_t active_instances = 0;
    std::string detail;
};
using DebugEvalListener = std::function<void(const CellDebugEvalRequest&)>;
using ModuleRolloutListener = std::function<void(const CellModuleRolloutRequest&)>;
using WorldDrainListener = std::function<void(const CellWorldDrainRequest&)>;
// Squad validation relay records/listeners (acceptance-reroute batch) come from
// the network-free squad_wire_records.hpp (included above; shared with the cell
// kernel intake).
// Intent-family listener (slice 2, World→cell intent forwarding): the World
// sends the raw packed payload of a 932 internal_envelope in reverse over the
// registration connection; the cell host unpacks it and delivers it to the
// kernel. Synchronous callback outside the pump-context lock (same discipline
// as 962).
using IntentPayloadListener = std::function<void(const std::vector<std::uint8_t>&)>;

// Link-loss freeze reasons (L101 link-loss policy slice): kGraceExpired -- the
// link has been down beyond the grace window (link_grace_ms);
// kAdjudicationRejected -- 961 code 3/5/6 (old epoch replaced / contract
// incompatible / credential mismatch; the World has already isolated this
// executor -- this end self-freezes and must not keep producing authoritative
// side effects).
enum class LinkFreezeReason {
    kGraceExpired,
    kAdjudicationRejected,
};
using LinkFreezeListener = std::function<void(LinkFreezeReason)>;
using ReadmitListener = std::function<void()>;

// The current value in steady milliseconds (CLOCK_MONOTONIC). The WorldApp
// startup basis and the cell self-minted epoch share this monotonic domain, and
// tests and the host may explicitly inject the same basis.
static_assert(std::chrono::steady_clock::is_steady,
              "boot basis and registration windows require a steady clock");

std::uint64_t steady_now_ms();

// Registration ledger snapshot (written on the pump context, read cross-thread
// by the host/tests -- guarded by a mutex).
struct CellRegisterState {
    bool sent = false;    // A 960 has been sent at least once
    bool replied = false; // A 961 has been received
    bool accepted = false; // The most recent reply was accepted
    std::int32_t code = 0; // The most recent adjudication code (recorded verbatim from the acceptance surface, see acceptance_queue)
    std::uint64_t management_epoch = 0; // World management epoch carried back (§5.7)
    std::uint64_t assigned_cell_id = 0; // The cell ID confirmed by the World
    std::string detail;                 // The World's reply detail
    std::uint64_t attempts = 0;         // Number of 960 sends (first connect + reconnect dials accumulated)
    std::uint64_t replies = 0;          // Number of 961 replies
    bool frozen = false;                // Link-loss freeze has fired (unfreeze follows a 961 re-review acceptance)
};

class CellRegisterClient {
public:
    virtual ~CellRegisterClient() = default;

    // Assemble + first dial (async connect; false = config/route-table assembly
    // failure -- surfaced at the entry). Already running = true (idempotent).
    // After stop, start may be called again (re-dialing with the same epoch →
    // idempotent refresh).
    virtual bool start() { return true; }

    // Shut down (links close with the manager's destruction). Called on the
    // host's pump thread.
    virtual void stop() {}

    // Host pump: one link beat (connector/link send-receive/reconnect); the kUp
    // transition immediately sends 960.
    virtual void pump(std::uint64_t now_ms) { (void)now_ms; }

    // The link has completed its handshake (observation surface; not assembled
    // = false).
    virtual bool linkUp() const { return false; }

    // Per-link snapshots (DASH-1 dashboard read-only query surface): the real
    // implementation proxies the internal LinkManager; the empty implementation
    // (Null/Windows) returns an empty list.
    virtual std::vector<apollo::net::link::LinkSnapshot> snapshot_links() const {
        return {};
    }

    // Registration ledger snapshot (any thread).
    virtual CellRegisterState state() const { return {}; }

    // Self-reported drain state (host-injected; 0=serving 1=draining 2=drained,
    // same contract as 956/957. Default 0 -- with no reported drain state, the
    // registration is recorded as serving).
    virtual void setReportedDrainState(std::int32_t drain_state) {
        (void)drain_state;
    }

    // Self-reported load (host-injected; 0-100 percentage scale, used by the
    // acceptance surface for lowest-load-first adjudication. Default 0 -- with
    // nothing reported, registration records an idle load, same as the 960 load
    // field's default contract).
    virtual void setReportedLoad(std::int32_t load) { (void)load; }

    // Self-reported readiness (host-injected; false = do not claim new Spaces
    // but keep existing ownership. Default true -- an unwired host registers as
    // allocatable, consistent with existing behavior).
    virtual void setReportedReady(bool ready) { (void)ready; }

    // Space assignment listener (962; fires only on version advance, re-pushes
    // are idempotent). The listener is called synchronously on the pump context
    // (same discipline as 961 -- callback outside the lock, must not re-enter
    // pump/state).
    virtual void setSpaceAssignListener(SpaceAssignListener fn) { (void)fn; }

    // Management command listeners (slice 2): the World forwards 944/952/956
    // in reverse over the registration connection.
    virtual void set_debug_eval_listener(DebugEvalListener fn) { (void)fn; }
    virtual void set_module_rollout_listener(ModuleRolloutListener fn) { (void)fn; }
    virtual void set_world_drain_listener(WorldDrainListener fn) { (void)fn; }

    // Intent-family listener (slice 2): the World forwards the raw 932 envelope
    // in reverse over the registration connection.
    virtual void set_intent_listener(IntentPayloadListener fn) { (void)fn; }

    // Squad validation relay faces (04 §4.3 acceptance-reroute batch): the cell
    // host sends 972 upstream over the registration connection when a launch
    // accepts under the issuer=Base flag (link not up = best-effort skip — the
    // launch stays accepted and enter reports CredentialMissing until the wire
    // credential lands; retry semantics belong to a later batch). World relays
    // 973/976 back over the same connection; listeners are synchronous
    // callbacks outside the pump-context lock (same discipline as 962 — must
    // not re-enter pump/state).
    virtual void sendSquadValidationRequest(std::uint64_t request_id,
                                            std::uint64_t party_id,
                                            std::uint64_t instance_id,
                                            std::uint64_t cell_id,
                                            const std::string& members_csv) {
        (void)request_id;
        (void)party_id;
        (void)instance_id;
        (void)cell_id;
        (void)members_csv;
    }
    virtual void set_squad_validation_listener(SquadValidationListener fn) { (void)fn; }
    virtual void set_squad_credential_listener(SquadCredentialListener fn) { (void)fn; }

    // Management command replies (cell→World, sent in reverse over the
    // registration connection). Link not connected = best-effort surface stays
    // silent (the World returns them to the original request peer; fleetctl/
    // admin adjudicates with a timeout and resend).
    virtual void sendDebugEvalResult(const CellDebugEvalResult& result) {
        (void)result;
    }
    virtual void sendModuleRolloutReply(const CellModuleRolloutReply& reply) {
        (void)reply;
    }
    virtual void sendWorldDrainReply(const CellWorldDrainReply& reply) {
        (void)reply;
    }

    // Deferred intent acknowledgment (929 cell_intent_ack; slice 2 intent
    // forwarding return path): after execution at the cell host's tick boundary,
    // it is sent back to the World over the registration connection, and the
    // World's M1LinkServer forwards it to the gateway via gateway_link(). Link
    // not connected = best-effort surface stays silent.
    virtual void sendIntentAck(std::uint64_t request_id, std::int32_t code,
                               const std::string& message) {
        (void)request_id;
        (void)code;
        (void)message;
    }

    // 939 client_deliver downstream (slice 3 standalone cell return path): the
    // cell host produces client frames within a tick and sends them back to the
    // World over the registration connection, and the World's M1LinkServer
    // forwards them to the gateway via gateway_link(). Link not connected =
    // best-effort surface stays silent (queued resend after a disconnect is
    // handled by the World-side Reliable surface).
    virtual void sendClientDeliver(std::uint64_t session_id, std::uint32_t gateway_id,
                                   const std::vector<std::uint8_t>& payload) {
        (void)session_id;
        (void)gateway_id;
        (void)payload;
    }

    // Number of recorded (version-advanced) assignments (observation surface).
    virtual std::size_t space_assign_count() const { return 0; }

    // Remote destruction acknowledgment (969, L134 two-cell reclaim confirmation
    // batch): after a successful local remove_space, the cell host sends it back
    // to the World over the registration connection -- the World uses it to
    // confirm the remote reclaim took effect (D14 assertion #4). A link that is
    // not kUp = best-effort surface skips it (World-side accounting is the
    // confirmation surface, with no dedicated downstream; a missed confirmation
    // is resent with a subsequent reclaim). request_id is client-monotonically
    // assigned.
    virtual void sendSpaceReclaim(std::uint64_t space_id) { (void)space_id; }

    // Link-loss freeze listener (L101 link-loss policy slice): a link down
    // beyond link_grace_ms fires kGraceExpired once per loss episode; 961 code
    // 3/5/6 fires kAdjudicationRejected (old epoch replaced / contract
    // incompatible / credential mismatch = the World has isolated this
    // executor, self-freeze and stop authoritative side effects). readmit: a
    // 961 accepted (code 1/2, the World accepts this end again) unfreezes --
    // link recovery alone does not unfreeze (§4 no self-unfreeze; re-review
    // follows the adjudication). All are synchronous callbacks outside the
    // pump-context lock (same discipline as 962 -- must not re-enter
    // pump/state).
    virtual void set_link_freeze_listener(LinkFreezeListener fn) { (void)fn; }
    virtual void set_readmit_listener(ReadmitListener fn) { (void)fn; }
};

// Factory: actively dials world_host:world_port, records 961s by request_id.
std::unique_ptr<CellRegisterClient> makeCellRegisterClient(CellRegisterConfig config);

} // namespace world_app
