#pragma once

// WorldApp — the management-role shell of the world binary (after the L98
// first slice; slice 3 closed out with the removal of the embedded execution
// kernel).
//
// Responsibility split (todo P2 L98): the simulation loop, WorldHost/Scene/
// Avatar, AOI, combat, and Lua all live in the execution kernel CellApp
// (cell_app.hpp) and its separate cellServer host; this type keeps only the
// management face — the M1 transport endpoint (m1Link_), cell registration,
// management command intake, and forwarding of commands to the execution side
// (from slice 2, 932/944/952/956 are forwarded back over registered cell
// connections).

#include "world_app/config.hpp"
#include "world_app/acceptance_queue.hpp"
#include "world_app/m1_link_server.hpp"
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace world_app {

namespace protocol = apollo::protocol;

class M1PositionProjectionClient;

// WorldApp server (manager role: transport + management orchestration;
// does not carry the simulation domain)
class WorldApp {
public:
    explicit WorldApp(const WorldAppConfig& config);
    ~WorldApp();

    // Start the server (M1 endpoint listening + management pump thread).
    void start();

    // Stop the server (management pump thread stops → M1 endpoint stops).
    void stop();

    // Whether it is running (driven by the management lifecycle).
    bool isRunning() const { return running_; }

    // M1 link receiving end (M1 upper-layer wiring batch 2b-ii): an
    // InterServerLink passive endpoint through which the gateway delivers cell
    // intents (924-928 contract family); listenPort reports the actual port in
    // use.
    M1LinkServer& m1Link() { return *m1Link_; }

    // Management-side dialing-face pre-tick hook (L123 service registration
    // dialing batch): called by the management pump on every tick (the hook
    // body reads members each tick, so there is no race surface); empty = none.
    void set_manager_pre_tick(std::function<void(std::uint64_t now_ms)> hook) {
        managerPreTick_ = std::move(hook);
    }

    // Execution position projection publisher injection (L115 position
    // projection first slice): not owned (wired by the host, lifetime outside
    // WorldApp). Inject before the management pump starts (set marks seed
    // pending — after journal load, the first tick pours committed ownership
    // into the publishing mirror, and kUp replay delivers it to the directory).
    void set_position_projection(M1PositionProjectionClient* client) {
        projection_ = client;
        projectionSeedPending_ = client != nullptr;
    }

    // ---- cell registration ledger (960/961, L101 registration first slice)
    // ----
    // Registry entry: logical ID + start epoch + self-reported face
    // (address/capability/load/drain/ready)
    // + link peer self-reported name (replies and subsequent commands look up
    // the link by name). registered_at_ms =
    // last-heard (steady-clock milliseconds, refreshed at each acceptance; the
    // removal baseline for the cellExpiryMs heartbeat
    // expiry window).
    struct CellRegistration {
        std::uint64_t cell_id = 0;
        std::uint64_t start_epoch = 0;
        std::string host;
        std::int32_t port = 0;
        std::int32_t capabilities = 0;
        // Contract compatibility projection (960 version/compatibility ruling
        // slice): acceptance rules on the same value, and the registration
        // keeps the declared value for observation (the registry stores only
        // accepted entries — the projection must equal World's own value, and
        // the observation face proves the ruling has passed). Zero is not
        // stored (undeclared → reject code 5).
        std::int64_t compat = 0;
        std::int32_t load = 0;
        std::int32_t drain_state = 0;
        bool ready = false;
        std::uint64_t registered_at_ms = 0;
        std::string peer;
        // Disconnect-suspect (L101 disconnect-suspect slice): set when the
        // control link drops (M1 on_down; the pump context is this table's
        // single-writer thread) — per the gap table §line71, mark first for
        // reconciliation after a disconnect; cleared only by an accepted 961
        // recheck (re-registration of the same ID ruled accepted = the live
        // incarnation is back); expiry removal takes the whole entry.
        bool suspect = false;
        // World's unilateral retirement intent (L104 retirement slice; a
        // separate face from the self-reported drain_state): self-reported
        // drain_state is the cell's own activity state, while this bit is
        // World's scheduling decision — begin_cell_retire sets it to stop
        // assigning new Spaces to that cell and release its owned assignments
        // (natural drain, no forced abort of in-flight activity);
        // cancel_cell_retire clears it (cancellable if not yet exited).
        // Acceptance refreshes do not change this bit (World state is not
        // overridden by cell self-reports); replacement by a new epoch keeps
        // it (no reassignment while retiring; an explicit cancel is required);
        // expiry removal takes the whole entry.
        bool retire = false;
    };
    // Read-only observation face of the registry (pump-context terms, same
    // single writer as world state — acceptance points mutate the table in the
    // M1 pump context, the read face serves tests/management; holding a
    // returned pointer across threads violates single-writer discipline).
    std::size_t registered_cell_count() const { return cellRegistrations_.size(); }
    const CellRegistration* find_cell_registration(std::uint64_t cell_id) const;
    // Number of suspect entries (L101 disconnect-suspect slice observation
    // face; polling terms same as registered_cell_count)
    std::size_t suspect_cell_count() const;

    // ---- Space assignment table (962, L101 assignment face first slice +
    // L104 ready/drain/load ruling) ----
    // Assignment entry: space_id → (owning cell + assignment version). Pool =
    // config.assignSpaces; policy = not-ready or draining cells claim nothing
    // (a live process is not necessarily assignable, and existing ownership is
    // preserved), and among claimable candidates the lowest load claims
    // exclusively all unassigned Spaces in the pool (code 1/2 acceptance pushes
    // the current assignment immediately), while Spaces already owned by others
    // are neither migrated nor reassigned — rebalancing/topology versions
    // arrive with the L108 topology batch. Observation face uses the same
    // terms as the registry (single writer in the pump context).
    struct SpaceAssignment {
        std::uint64_t space_id = 0;
        std::uint64_t cell_id = 0;
        std::uint64_t version = 0;  // independent monotonic per Space (first assignment in this slice = 1)
    };
    std::size_t assigned_space_count() const { return spaceAssignments_.size(); }
    const SpaceAssignment* find_space_assignment(std::uint64_t space_id) const;
    // Layout epoch observation face (L120 topology producer wiring;
    // pump-context single-writer terms, tests/host read on the same thread —
    // same terms as assigned_space_count).
    std::uint64_t topology_version() const { return topology_version_; }
    // Reconciliation conflict set (disconnect reconciliation batch B
    // observation face; polling terms same as registered_cell_count):
    // Spaces whose 967 self-report fails to check against authoritative
    // ownership (version conflict / unregistered authority — a Space outside
    // the pool). Frozen face: no claim, no release, no push (§4); unfreezing
    // comes with the reconciliation-repair batch.
    std::size_t conflicted_space_count() const { return conflictedSpaces_.size(); }
    // Number of ruled self-report entries (entries accepted and checked under
    // 967; the drop face — unregistered / stale incarnation / zero-request
    // reserved — is not counted).
    std::uint64_t space_report_count() const { return spaceReportCount_; }
    // Remote-destroy confirmation ledger (969, L134 two-cell reclaim
    // confirmation batch): space_id → the last confirming cell_id
    // (null = never confirmed). Not current state — reclaiming after a release
    // does not affect existing confirmation records (what is confirmed is
    // "that one remote destroy has taken effect"). Observation face uses the
    // same terms as space_report_count (single writer in the pump context;
    // tests/host read on the same thread).
    struct ReclaimConfirmation {
        std::uint64_t space_id = 0;
        std::uint64_t cell_id = 0;   // confirming (destroying) cell_id
        std::uint64_t count = 0;     // accumulated confirmations for this space
    };
    const ReclaimConfirmation* find_reclaim_confirmation(
        std::uint64_t space_id) const;
    std::uint64_t reclaim_done_count() const { return reclaimDoneCount_; }

    // ---- cell retirement orchestration (L104 retirement slice; management
    // face entry) ----
    // Single-writer discipline: call in the same context as driveCellRegistry
    // (acceptance points / the M1 pump thread = the registry table's
    // single-writer thread); calling from a kernel thread would mutate the
    // table concurrently with acceptance points. The management command entry
    // (contract face) is wired in a later batch; this batch delivers the
    // orchestration semantics themselves.
    // begin: set the retirement intent + release the ownership held by that
    // cell (owner zeroed, version unchanged) + push the current authoritative
    // view to it (in-flight activity drains naturally on the cell side, and
    // World no longer routes new work); returns whether it hit a registered
    // cell. Re-claiming released ownership is taken over by a qualified peer at
    // the next acceptance/refresh, lowest load first (version +1).
    bool beginCellRetire(std::uint64_t cell_id);
    // cancel: clear the retirement intent (the design says retirement can be
    // canceled before exit). Ownership stays as it is — anything already
    // re-claimed by another cell is not taken back (no migration or
    // reassignment), and anything still released (owner=0) is picked up by a
    // qualified peer at the next acceptance. Returns whether it hit a
    // registered cell.
    bool cancelCellRetire(std::uint64_t cell_id);
    // Number of retirement-intent entries (observation face, same terms as
    // suspect_cell_count)
    std::size_t retired_cell_count() const;

private:
    struct PendingCellReply {
        std::string fleetctl_peer;
        std::string cell_peer;
        std::uint64_t sent_at_ms = 0;
    };
    // ---- management face (all executed within the management pump thread:
    // driven by the M1 pump on each tick) ----

    // Module rollout orchestration intake (952): slice 2 forwarding — sent
    // back over the registered cell connection; after the cell host handles it,
    // 953 is returned (onCellRolloutReply relays to the original fleetctl peer).
    void onM1ModuleRollout(const std::string& peer, const ModuleRolloutRequest& request);

    // World drain intake (956): slice 2 forwarding — sent back over the
    // registered cell connection; after the cell host handles it, 957 is
    // returned (onCellDrainReply relays to the original fleetctl peer).
    void onM1WorldDrain(const std::string& peer, const WorldDrainRequest& request);

    // Script debug eval intake (944, §7.1 attach transport; pump context):
    // slice 2 forwarding — 944 is sent back over the registered cell
    // connection; after the cell host handles it, 945 is returned
    // (onCellEvalResult relays to the original fleetctl peer). No qualified
    // cell = immediate reply.
    void onM1DebugEval(const std::string& peer, const DebugEvalRequest& request);

    // cell registration intake (960, L101 registration first slice; pump
    // context, the registry table's thread exclusively, lock-free): epoch
    // rules (world-cell-management §4.4) — same-ID same-epoch re-registration
    // is an idempotent refresh, a new epoch replaces (a reboot re-epochs), and
    // an old epoch is refused and cannot overwrite; illegal (cell_id/
    // start_epoch = 0) is explicitly rejected. Reply 961 is carried
    // synchronously (management epoch = §5.7 passthrough).
    void onCellRegister(const std::string& peer, const CellRegisterRequest& request);
    // Retire management command intake (963→966, L104 retire management command
    // face; pump context = the registry table's single-writer context): begin
    // sets the intent and returns to the pool, cancel clears only the intent;
    // unknown op / illegal cell_id rejected, unregistered target an explicit
    // miss. Reply 966 is carried synchronously (management epoch = §5.7).
    void onCellRetire(const std::string& peer, const CellRetireRequest& request);
    // Reconciliation self-report intake (967, disconnect reconciliation batch
    // B; pump context = the registry table's writer context): check each entry
    // against the authoritative ownership table (world-reconciliation design §4)
    // — a match is kept; version conflict / unregistered authority enters the
    // conflict set (that Space is frozen: no claim, no release, no push); a
    // released-state report = convergence lag, not a conflict; reports from
    // unregistered sources / stale incarnations are dropped.
    void onCellSpaceReport(const std::string& peer, const CellSpaceReport& report);
    // Remote-destroy reply intake (969, L134 two-cell reclaim confirmation
    // batch; M1 pump context = the registry table's writer context, same as
    // onCellSpaceReport): bookkeeping only for a registered source + same
    // epoch + not suspect (reclaimConfirmations_, space_id → confirming
    // cell_id) — with this, World confirms the remote reclaim has taken effect
    // (D14 assertion #4). Bookkeeping does not rule ownership (the 962
    // full-pool authoritative view is the ruling carrier, per the 967
    // convention); no dedicated downlink.
    void onCellSpaceReclaimDone(const std::string& peer,
                                const CellSpaceReclaimDone& done);
    // Dynamic-create assignment intake (970→971, L134 dynamic-create
    // assignment path batch; pump context = the registry table / assignment
    // pool's single-writer context): World unilaterally mints a space_id
    // (monotonic counter, avoiding static-pool collisions) and assigns it to
    // the target cell — accepted only when the target is registered, ready,
    // not draining, not retiring (capability covers needs=0); after the
    // write-ahead journal A row (fsync first), push 962 and return 971. A
    // rejection (code 1/2) neither mints nor assigns. Reply 971 carries the
    // minted space_id synchronously (the caller uses it to initiate a later
    // 963 retire release).
    void onSpaceCreate(const std::string& peer, const SpaceCreateRequest& request);
    // 974 intake (D11 batch 2): reservation ledger bookkeeping + 975 reply
    // (synchronous in the management pump context).
    void onSquadCapacityRequest(const std::string& peer, const SquadCapacityRequest& request);
    // Cell execution-side reply intake (slice 2 World→cell command
    // forwarding): the cell host sends 945/953/957 back over the registered
    // connection; World associates them here by eval_id/request_id to the
    // original fleetctl/admin peer and returns the matching reply frame via
    // m1Link_.
    void onCellEvalResult(const std::string& peer, const CellEvalResult& result);
    void onCellRolloutReply(const std::string& peer, const CellRolloutReply& reply);
    void onCellDrainReply(const std::string& peer, const CellDrainReply& reply);
    void onCellIntentAck(const std::string& peer, const CellIntentAck& ack);
    // Registry expiry sweep (960 heartbeat batch; driven by the management
    // pump, same registry table writer context): if last-heard has not been
    // refreshed within cellExpiryMs, the whole entry is removed (World-side
    // ruling on heartbeat failure; re-registration after removal follows the
    // first-registration path in the intake face — epoch tombstones come with
    // the old-execution-side isolation batch). 0 = disabled.
    void driveCellRegistry();
    // Management journal load (L101 management log slice → batch A journal
    // v2): loaded before the start() gate opens (no concurrent writer);
    // terminal-state rebuild from T/A/R/B rows + B row mints the start epoch
    // (see world_app.cpp). recordEpochWatermark = align the in-memory
    // watermark and persist only on advance.
    void loadWorldJournal();
    void recordEpochWatermark(std::uint64_t cell_id, std::uint64_t epoch);
    // Single entry point for journal v2 row append (batch A): append + flush
    // then return. The "push 962 only on success" declaration gate is ruled by
    // the caller — an A-row failure rolls back the claim without declaring it
    // (write-ahead), while R/B-row failures warn and degrade (batch 30,
    // availability first). Journal off = in-memory-only semantics, always
    // succeeds.
    bool appendJournalRow(const std::string& row, bool durable = false);
    // Disconnect-suspect marking (L101 disconnect-suspect slice): M1
    // on_peer_down callback (pump context = the management pump thread, with
    // the registry table's writer mutating the table directly). When a peer
    // matches a registered entry, suspect is set; an unknown peer (a
    // gateway/admin link) has no registration = no action.
    void onPeerLinkDown(const std::string& peer);
    // In-flight association ledger sweep (shared by disconnect/expiry;
    // management-pump thread exclusive): when the target cell disconnects,
    // accounts are dropped and an explicit "cell link lost" is replied;
    // accounts with no reply beyond cellExpiryMs are swept the same way.
    void dropCellReplyAccountsForPeer(const std::string& peer);
    void sweepExpiredCellReplyAccounts(std::uint64_t now_ms);
    // Assignment push (962, sent synchronously inside the intake point): rule
    // claim eligibility from this entry's self-reported face
    // (ready/drain/load) — first assignment is version 1, re-claim of a
    // released (owner=0) space bumps the version +1, a refresh of spaces
    // already owned by this cell keeps the version, and spaces owned by other
    // cells get a revocation marker (no migration or reassignment), pushed
    // entry by entry over that cell's peer link; both code 1/2 acceptances
    // push (assignments survive a link re-dial — the cell side applies them
    // idempotently, deduplicating by version).
    void pushSpaceAssignments(const std::string& peer, const CellRegistration& reg);
    // Lowest-load-first ruling (registry table read-only): whether there
    // exists in the registry a candidate that is ready, not draining, not
    // retiring, covers needs, and has a load strictly below load (excluding
    // itself); true = this cell yields. needs participates in the ruling to
    // prevent a qualified cell handing ownership to an unqualified lower-load
    // peer (the yield target must also qualify).
    bool lower_load_peer(std::uint64_t cell_id, std::int32_t load,
                         std::int32_t needs) const;
    // Expiry release (same context as driveCellRegistry, the registry
    // table's writer thread): zero the ownerships held by that cell, version
    // unchanged, entries kept (see the spaceAssignments_ note). Releasing
    // also pushes a 962 ready=0 revocation marker over that cell's registered
    // link (L134 two-cell reclaim confirmation batch: after the cell side's
    // remove_space succeeds it confirms the remote destroy via a 969 reply —
    // D14 #4).
    void releaseCellSpaces(std::uint64_t cell_id);
    // Committed-ownership projection publish (L115, sent directly in the
    // management pump context): claim/reclaim push ready=1 (called after the
    // journal A row is persisted), release pushes a cell_id=0 tombstone
    // (called after the R row); management_epoch shares its source with 962
    // (config_.m1AuthorityEpoch). An absent publish plane (not injected / face
    // off) = no-op — the directory converges via kUp replay and the next
    // ownership change.
    // topology_version = layout epoch (L120 topology producer wiring): the
    // caller advances topology_version_ after each committed layout change
    // (claim/reclaim/release) and passes that value here, carried with 968
    // (0 = undeclared — before the first change after a fresh start / restart).
    void publishProjection(std::uint64_t space_id, std::uint64_t cell_id,
                           std::uint64_t version, std::uint64_t topology_version,
                           const std::string& cell_host, std::uint32_t cell_port,
                           bool ready);
    // Target cell peer selection (slice 2 forwarding): the link peer
    // self-reported name of the first registered cell that is ready, not
    // draining, not retiring; returns an empty string if no target qualifies.
    // Management commands (932/944/952/956) are addressed and forwarded
    // through this.
    std::string firstReadyCellPeer() const;
    // Management-command cell peer selection: the first registered, not
    // retiring, not suspect cell (ready / not draining not required — a
    // draining cell should still receive 952/956 status/begin commands).
    std::string firstRegisteredCellPeer() const;
    // Simulation input routing selection (multi-cell batch): follows the 932
    // envelope routing hints (space_id first → the cell that authoritatively
    // owns the space; next the cell_id hint; then fall back to
    // firstReadyCellPeer). 0 / unassigned / unserviceable owning cell falls
    // back level by level — the single-cell batch (hints absent) behaves the
    // same as first-ready. An empty return = no cell can serve it (the caller
    // replies immediately that the simulation is not hosted).
    std::string routeIntentPeer(std::uint64_t space_id, std::uint64_t cell_id) const;
    // eval reply outlet (945 debug_eval_result; the link is looked up by peer
    // name, unknown = silently dropped).
    void sendM1EvalReply(const std::string& peer, std::uint64_t eval_id, bool ok,
                         const std::string& result, const std::string& error);

    WorldAppConfig config_;

    // Squad capacity view (D11 issuer=Base batch 2 bridge, 04 §4.3 S03 slot
    // semantics): target instance known = present in the assignment table;
    // draining = the owning cell's self-reported drain_state or World's retire
    // intent; the cell's raw free value = the config-face squadSlotsPerCell
    // (the true self-reported capacity swaps in with the S03 landing batch).
    // Ledger holds are deducted here (effective free = raw − hold).
    // Single-writer terms: both the 974 intake and the reclaim sweep run in
    // the management pump context.
    class SquadCapacityBridgeView final : public SquadCapacityView {
    public:
        WorldApp* owner = nullptr;
        bool instance_known(std::uint64_t cell_id,
                            std::uint64_t instance_id) const override;
        bool instance_draining(std::uint64_t cell_id,
                               std::uint64_t instance_id) const override;
        std::int32_t free_slots(std::uint64_t cell_id) const override;
    };
    SquadCapacityBridgeView squadCapacityView_;
    // In-class initialization: config_ is declared earlier and already
    // initialized (an NSDMI may reference a this member).
    SquadReservationLedger squadLedger_{squadCapacityView_, config_.squadGrantWindowMs};

    std::unique_ptr<M1LinkServer> m1Link_;
    // Management-side dialing-face pre-tick pump (L123): injected via
    // set_manager_pre_tick, called on every management pump tick
    std::function<void(std::uint64_t)> managerPreTick_;
    // Execution position projection publish face (L115; wired by the host, not
    // owned; publish is called directly in the management pump context — same
    // thread as the assignment/release paths, lock-free surface). Seed pending
    // = after journal load, the first tick pours committed ownership into the
    // publishing mirror (first tick of the WorldApp::start pump thread, same
    // context as driveCellRegistry).
    M1PositionProjectionClient* projection_ = nullptr;
    bool projectionSeedPending_ = false;

    // M1 eval association ledger (944 intake face; management-pump thread
    // exclusive): eval_id → original requester and target cell/timestamp.
    // Accounts are dropped on a failed reply or a target-cell disconnect;
    // remaining in-flight entries are swept at cellExpiryMs. 0 = never expires
    // (same terms as the registry face).
    std::unordered_map<std::uint64_t, PendingCellReply> evalReplyPeers_;
    // Slice 2 forwarding association ledger (World→cell commands): 944 eval_id
    // → the original fleetctl peer; 952/956 request_id → the original fleetctl
    // peer. Cell replies are relayed by looking up the table by id.
    std::unordered_map<std::uint64_t, PendingCellReply> rolloutReplyPeers_;
    std::unordered_map<std::uint64_t, PendingCellReply> drainReplyPeers_;
    // cell registration ledger (960, L101 registration first slice): cell_id →
    // registration; epoch ruling happens in the intake point (thread-exclusive
    // and lock-free).
    std::unordered_map<std::uint64_t, CellRegistration> cellRegistrations_;
    // Epoch watermarks (L101 old-execution-side isolation slice): cell_id →
    // highest start epoch this process has accepted (the fact source for
    // refusing stale-incarnation re-registrations; persisted as B-row
    // watermarks).
    std::unordered_map<std::uint64_t, std::uint64_t> cellEpochWatermarks_;
    // Journal-known ownership masters (batch A load terminal-state rebuild):
    // cell_id → load time. After a restart, the first registration of the same
    // cell with the same epoch does not re-push that Space (the owned-state
    // rebuild is complete); only a new-epoch replacement re-pushes (see the
    // loadWorldJournal terminal-state rebuild semantics).
    std::unordered_map<std::uint64_t, std::uint64_t> pendingJournalOwners_;
    // Assignment table (962): space_id → ownership + version (single-writer
    // context).
    std::unordered_map<std::uint64_t, SpaceAssignment> spaceAssignments_;
    // Dynamic-create assignment (L134 dynamic-create assignment path batch):
    // the next minted space_id (monotonic). Load aligns to
    // max(pool id ∪ D-row id ∪ A-row space) + 1 — a restart never re-mints an
    // already-minted id (for the lost-journal freeze face, see also
    // journalMissingAtBoot_); journal off = in-memory-only semantics, aligned
    // to the pool id. Single-writer context, same terms as spaceAssignments_.
    std::uint64_t nextDynamicSpaceId_ = 0;
    // Dynamic-mint markers (journal D-row replay, L134 dynamic-create
    // assignment path batch): space_id ∈ set = a dynamic space — at load time,
    // out-of-pool D-row entries are rebuilt as usual (older records left by a
    // static-pool config change are still skipped, so batch B reconciliation
    // semantics stay intact). Single-writer context, same as spaceAssignments_.
    std::unordered_set<std::uint64_t> mintedDynamicSpaces_;
    // Layout epoch (L120 topology producer wiring, D07 topology version
    // domain): a global monotonic counter — advanced on every committed layout
    // change (claim/reclaim/release, after the journal A/R row is persisted);
    // carried with 968. 0 = undeclared (before the first change after a fresh
    // start / restart — a restart resets to 0, and it advances from the next
    // change; the directory rules on the assignment_version watermark, this
    // domain is only a carrier and does not rule, so a restart reset to 0 does
    // not trigger rejection). Single-writer context, same terms as
    // spaceAssignments_.
    std::uint64_t topology_version_ = 0;
    // Reconciliation conflict set (967, disconnect reconciliation batch B):
    // set of space_ids (each such Space is frozen).
    std::unordered_set<std::uint64_t> conflictedSpaces_;
    std::uint64_t spaceReportCount_{0};
    // Remote-destroy confirmation ledger (969, L134 two-cell reclaim
    // confirmation batch): space_id → confirming cell_id + accumulated count.
    // Single-writer context (M1 pump thread), same terms as spaceAssignments_;
    // the count face = the total number of booked replies (the drop face is
    // not counted).
    std::unordered_map<std::uint64_t, ReclaimConfirmation> reclaimConfirmations_;
    std::uint64_t reclaimDoneCount_ = 0;
    // Empty-log missing evidence (§2): the journal file is missing, so the
    // first cell dial-in forms evidence of the old management relationship;
    // true = the whole pool is frozen, no new assignments.
    bool missingJournal_ = false;
    // Journal enabled in config and the file was missing at boot load (§2
    // vacuum-first-start candidate state).
    bool journalMissingAtBoot_ = false;
    // Journal volume lock (L101): cross-restart single-writer exclusion
    // (acquired when loading before start).
    bool volumeLocked_{false};
    // Management log batch minimal reconciliation face: the count of Spaces
    // that have passed the 967 recheck and match the authoritative terminal
    // state.
    std::uint64_t reconciledSpaceCount_ = 0;

    // Management shell runtime state (no embedded execution kernel)
    std::atomic<bool> running_{false};
    // Management shell pump thread: M1 transport pump + registry advancement.
    std::thread managerThread_;
};

} // namespace world_app
