#pragma once

#include "apollo/game/battle/battle_runtime.hpp"
#include "apollo/game/core/entity.hpp"
#include "apollo/game/social/party.hpp"
#include "apollo/game/world/scene_descriptor.hpp"
#include "apollo/game/world/world.hpp"
#include "squad_instance/admission_credential.hpp"
#include "squad_instance/settlement_ledger.hpp"
#include "squad_instance/settlement_credential_store.hpp"
#include "squad_instance/settlement_record_store.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace squad_instance {

// Squad creation request admission (P2 starting item): validate party/members/count/admission, pick a World with
// capacity, then create a dedicated Instance and a temporary Scene. Directory authority (which World and
// Instance a player is in) stays with Login's OnlineDirectory; this service owns the squad→instance
// business binding. The real upstream link (client→Gateway→World) is wired up in a later item.

enum class LaunchError : std::uint32_t {
    Ok = 0,
    InvalidRequest,   // map_id or other request fields invalid
    PartyNotFound,    // party does not exist
    NotLeader,        // requester is not the leader
    PartyTooLarge,    // member count exceeds the admission cap
    MemberOffline,    // a member is offline (online predicate returned false)
    MemberBusy,       // a member is already bound to an active instance
    NoWorldCapacity,  // every registered World is at capacity
    SpawnRejected,    // spawn rejected (local creation failed / remote World refused)
    Draining,         // this World is draining (P4 drain update batch): stop allocating new instances
};

struct LaunchRequest {
    std::uint64_t party_id = 0;
    std::uint64_t requester_id = 0;  // must be the leader
    std::uint64_t map_id = 0;        // map asset id of the temporary Scene (non-zero)
    std::string map_name;            // empty means use the default name
    float width = 1000.0f;
    float height = 1000.0f;
};

struct LaunchResult {
    LaunchError error = LaunchError::Ok;
    std::uint32_t world_id = 0;
    std::uint64_t instance_id = 0;
    std::uint64_t scene_id = 0;
};

struct ActiveSquadInstance {
    std::uint64_t party_id = 0;
    std::uint32_t world_id = 0;
    std::uint64_t instance_id = 0;
    std::uint64_t scene_id = 0;
    std::vector<std::uint64_t> members;  // party snapshot taken at admission
};

// Spawn, goal and failure-judgment parameters (P2): goal completion and timeout failure drive the Instance into settlement.
struct GameplayGoal {
    std::uint64_t monsters_to_defeat = 0;  // target kill quota (non-zero)
    std::uint64_t timeout_ticks = 0;       // gameplay timeout in ticks (0 = unlimited)
};

struct GameplayProgress {
    bool goal_set = false;
    std::uint64_t monsters_to_defeat = 0;
    std::uint64_t monsters_spawned = 0;
    std::uint64_t monsters_defeated = 0;
    std::uint64_t ticks_elapsed = 0;  // Instance gameplay clock (starts at Running)
    bool timed_out = false;           // failure verdict: timed out
    bool all_exited = false;          // failure verdict: all members exited during Running
    std::vector<std::uint64_t> monsters_alive;  // entity ids of living monsters (targets of kill reports)
};

// Member online predicate: false = deny admission. If unset, the online check is skipped (the authoritative online directory lives
// on the Login side; the host wires this from its own session surface).
using MemberOnlineFn = std::function<bool(std::uint64_t player_id)>;

// Remote World spawn hook (called when the local World is full and work moves remote): returns {instance_id, scene_id};
// nullopt = remote refusal. A later item replaces this hook with a real cross-process link.
using RemoteSpawnFn = std::function<std::optional<std::pair<std::uint64_t, std::uint64_t>>(
    std::uint32_t world_id, const LaunchRequest& request)>;

// Instance lifecycle hooks (host-wired; must be invoked synchronously on the host gameplay thread — ScriptRuntime
// thread ownership is guaranteed by the hook host):
//   started: when gameplay starts (Waiting→Running; host creates the instance-private script state);
//   closing: just before the terminal-state release (host destroys the private script state and leftover instance content).
using InstanceStartedFn = std::function<void(std::uint64_t instance_id, std::uint64_t scene_id)>;
using InstanceClosingFn = std::function<void(std::uint64_t instance_id)>;

class SquadInstanceService {
public:
    SquadInstanceService(apollo::game::social::PartyManager& parties,
                         apollo::game::world::World* local_world,
                         std::uint32_t local_world_id);

    // ---- wiring ----
    void register_world(std::uint32_t world_id, std::size_t max_instances);
    void set_max_squad_size(std::size_t max_members) noexcept;  // defaults to Party::kMaxMembers
    void set_member_online(MemberOnlineFn fn);
    void set_remote_spawner(RemoteSpawnFn fn);
    // Drain gate (P4 drain update batch, same contract as OnlineDirectory::set_drain): while closed,
    // launch rejects new requests (LaunchError::Draining); existing instances continue enter/start/settlement/
    // and teardown — the wait surface is active_count() reaching zero; recovery is process replacement (instance transient state dies with
    // the process; settlement ledger restore backfills markers to prevent double crediting), with no in-place un-drain.
    void set_drain(bool on) noexcept { drain_.store(on, std::memory_order_release); }
    bool draining() const noexcept { return drain_.load(std::memory_order_acquire); }

    // ---- admission ----
    LaunchResult launch(const LaunchRequest& request);

    // ---- member entry and gameplay start (P2: only admitted snapshot members may enter; first entry drives
    // Create→Initialize→Waiting; once all are present the leader starts Waiting→Running) ----
    enum class EnterError : std::uint32_t {
        Ok = 0,
        NoBinding,      // squad has no active instance
        NotLocal,       // instance is not in this World (cross-process entry comes in a later item)
        NotRoster,      // not a member from the admission snapshot
        StateRejected,  // instance state disallows it (not Waiting/Running, or transition failed)
        Duplicate,      // duplicate entry
        NotLeader,      // start requester is not the leader
        NotAllEntered,  // some members have not entered
        CredentialMissing,       // no admission credential (required once the D11 admission surface is enabled)
        CredentialExpired,       // credential expired (one of four negative cases)
        CredentialNotTarget,     // credential target mismatch (wrong instance, one of four negative cases)
        CredentialConsumed,      // credential already consumed (replay, one of four negative cases)
        CredentialRosterChanged, // eligibility changed (roster snapshot mismatch, one of four negative cases)
    };
    EnterError enter(std::uint64_t party_id, std::uint64_t player_id);
    EnterError start_gameplay(std::uint64_t party_id, std::uint64_t requester_id);

    // ---- boundary close-out (P2: nobody entered / all exited / disconnect / disband / process failure) ----
    // Member leave (same contract for disconnects): all members leaving during Running = failure verdict (nobody left to continue),
    // enters the settlement path (no success reward); re-entry after leaving goes through the enter admission window.
    enum class LeaveError : std::uint32_t {
        Ok = 0,
        NoBinding,      // squad has no active instance
        NotLocal,       // instance is not in this World
        NotRoster,      // not a member from the admission snapshot
        NotInInstance,  // on the roster but not present
    };
    LeaveError leave(std::uint64_t party_id, std::uint64_t player_id);

    // Policy close-out (hung with no entries / party disbanded / host shutdown drain): cancel-and-destroy —
    // callable from any pre-settlement phase (Create..Running); evict from the roster → cancel (no
    // success reward) → terminal chain → double reclaim. Returns false once in settlement or with no binding (use
    // dismiss during settlement).
    bool abort(std::uint64_t party_id);

    // ---- spawn and goal/failure judgment (P2: drives the Instance into the settlement phase) ----
    // Instance spawn entity (kill target for goal judgment): minimal type; gameplay content is added in later items.
    class MonsterEntity : public apollo::game::core::Entity {
    public:
        explicit MonsterEntity(apollo::game::core::EntityId id)
            : apollo::game::core::Entity(id, "monster") {}
    };

    enum class GameplayError : std::uint32_t {
        Ok = 0,
        NoBinding,       // squad has no active instance
        NotLocal,        // instance is not in this World
        NotRunning,      // instance is not in the Running gameplay phase (includes already in settlement / terminal)
        InvalidRequest,  // spawn count is zero
        InvalidGoal,     // target kill quota is zero
        AlreadySet,      // goal already set (one goal per instance)
        NoGoal,          // spawn or report before the goal was set
        WaveTooLarge,    // cumulative spawns exceed the goal quota
        UnknownMonster,  // reported kill entity does not belong to this instance
    };

    // Goal setting: only during the Running gameplay phase, once per instance. The timeout baseline is the Instance gameplay clock
    // at the time of setting.
    GameplayError set_goal(std::uint64_t party_id, const GameplayGoal& goal);
    // Spawn: monster entities enter the instance-private Scene; the cumulative count must not exceed the goal quota.
    GameplayError spawn_wave(std::uint64_t party_id, std::uint64_t count);
    // Kill report: only living monsters of this instance count; reaching the kill quota satisfies the goal completion verdict,
    // and Instance.finish() enters the settlement phase on the next gameplay tick (success path — accepted kills first
    // feed their score into the battle input stream, then settle). reporter = reporting player (battle score attribution;
    // 0 = unattributed — the score still counts as an event via the normal battle path but is not credited to any player).
    GameplayError report_monster_defeated(std::uint64_t party_id,
                                          std::uint64_t monster_entity_id,
                                          std::uint64_t reporter_player_id = 0);
    // Advance the gameplay clock (drives Instance tick); crossing the timeout line triggers the failure verdict,
    // with Instance.cancel() entering the settlement phase (failure path, no success reward).
    GameplayError advance_tick(std::uint64_t party_id, std::uint64_t ticks = 1,
                               double delta_seconds = 0.0);
    // Goal and progress query; returns nullopt when unbound or the instance is not local.
    [[nodiscard]] std::optional<GameplayProgress> gameplay(
        std::uint64_t party_id) const;

    // ---- idempotent settlement crediting (P2-4: business acceptance + durable credential commit + retry/failure/recovery) ----
    // Business sink wiring (settlement migrated in P1; must be set before launch): anchor write authority lies with Base;
    // the only crediting path is returning the business request (958/959); this domain holds no anchor pointer (todo L84
    // cross-domain discipline: never use a local Anchor pointer across the boundary to mutate profile data).
    void set_business_sink(SettlementLedger::BusinessSink fn);

    // ---- L132 settlement ID generation-domain wiring ----
    // when wired: opening settlement ID = (salt << 32) | instance number (settlement_id.hpp contract)
    // — the instance number is a bare in-process counter (resets to 1 on restart), so using it directly as a settlement ID collides across
    // generations when the process restarts or multiple cells coexist; Base's dedup loop then misjudges it as a duplicate and silently drops the reward. The salt folds the
    // process incarnation (world/cell/start_epoch). Unwired (0) = legacy contract:
    // use instance_id directly (test stubs compatible, zero regression).
    void set_settlement_id_salt(std::uint64_t salt) noexcept {
        settlement_id_salt_ = salt;
    }

    // ---- D11 entry-admission credential wiring (trusted binding for cell admission) ----
    // when enabled: launch admission close-out issues a time-limited, single-use credential per member of the snapshot;
    // enter verifies the credential first (four negative cases) before allowing entry. Disabled = no credential surface (test stub
    // compatible, zero regression). issuer = issuing party (this slice self-signs at the admission surface; Base switches to issuing after World
    // reserves capacity, in a later link batch). ttl_ms = validity period (0 = no expiry).
    void enable_admission_credentials(std::string issuer, std::uint64_t ttl_ms);
    // Issuer=Base chain switch-over (04 §4.3 acceptance-reroute batch): after enabling,
    // launch no longer self-issues (the acceptance face stops stamping credentials itself);
    // wire-issued credentials pushed down from Base enter the table through
    // ingest_admission_credential, while the enter admission five gates keep running on the
    // same face. Disabled (default) = self-issue semantics unchanged (zero regression).
    void set_wire_issued_credentials(bool on) noexcept { wire_issued_credentials_ = on; }
    // Wire credential write-in (issuer=Base chain): the credential is stored verbatim
    // (credential ID/timestamps/issuer are assigned by the issuing side); false = face not
    // enabled or credential id duplicate/illegal (replay drop surface).
    bool ingest_admission_credential(const AdmissionCredential& credential);
    // Admission surface access (for test clock control/direct testing; returns nullptr when disabled).
    [[nodiscard]] AdmissionCredentialFace* admission_face() noexcept {
        return admission_credential_face_.get();
    }

    // Settlement dedup credential wiring (real reward persistence): once set, each credit first durably commits the
    // (squad, player, score) credential before raising the business request — uncommitted entries are not credited. Unset = no credential
    // surface (test stub compatible). The directory hangs off the World data domain (derived by the host).
    void set_credential_dir(const std::string& dir);

    // ---- D13 settlement recovery record wiring (retain the unique settlement/recovery record until durable confirmation) ----
    // once set: opening an account creates a unique intent record keyed by stable settlement ID (pending); per-player credit
    // confirmations are recorded alongside it; the record is deleted only after all required confirmations (done) — failure cancellation sets cancelled
    // with no success reward, and keeps already-granted portions in the record (for later processing). Unset = no recovery
    // record surface (test stub compatible, zero regression).
    void set_settlement_record_dir(const std::string& dir);
    // Restart recovery scan: load existing records and **automatically redrive** pending ones (not durably confirmed —
    // members with a known intent but no confirmation are re-sent 958 with the same settlement ID; Base's dedup loop is the backstop against double crediting;
    // the unique record is deleted only after all required confirmations); members whose reward is unadjudicated (no intent) are not auto-
    // driven (manual repair surface) and their record is kept; cancelled/done records are archived and not driven.
    // Returns the number of pending records found (deleting records first would lose rewards permanently with no trace, so keep them).
    std::size_t ingest_restored_settlement_records();
    // Periodic redrive (retry cadence, D13 #1 Base delayed recovery backfill): only redrive pending records when >= interval
    // has elapsed since the last actual disk scan (same shape as ingest_restored_settlement_records —
    // members with a known intent but no confirmation are re-sent 958 with the same settlement ID; Base's dedup loop is the backstop against
    // double crediting). When link_ready=false (Base link not up), skip and **do not advance the cadence** — rescan immediately
    // once the link recovers (no tick dragging). interval <= 0 = disabled (scan only once at startup).
    // Returns the number of pending records redriven this time (0 = cadence not reached / disabled / link not up / nothing to do).
    // now is injected by the caller (host passes steady_clock::now() on the game tick; tests inject a synthetic time).
    std::size_t maybe_redrive_pending(std::chrono::milliseconds interval,
                                      std::chrono::steady_clock::time_point now,
                                      bool link_ready);
    // Recovery record query (acceptance/audit surface): returns the lifecycle state if a record exists, otherwise nullopt.
    [[nodiscard]] std::optional<SettlementLifecycle> settlement_record_state(
        std::uint64_t settlement_id) const;
    // Manual repair surface (D13 still missing: members with unadjudicated scores) — observation: names, among pending records, the admitted
    // members whose scores are unadjudicated (no intent) (who awaits adjudication, how many are confirmed); auto redrive only
    // fills in members with a known intent; the members listed here need manual score adjudication before being handed back to the auto surface.
    [[nodiscard]] std::vector<SettlementRepairEntry> settlement_repair_entries() const;
    // Reconciliation observation (D13 cancelled granted portions): for each cancelled record, the members and scores
    // durably confirmed before cancellation (facts that happened; the record is kept for later processing). This surface only reconciles
    // and never edits the ledger — the compensation policy is ruled elsewhere. No recovery record surface / no cancelled records = empty list.
    [[nodiscard]] std::vector<SettlementCancelledPartial>
    cancelled_settlement_partials() const;
    // Manual adjudication: supply a score (what should be granted) for an unconfirmed member of a pending record. Terminal records
    // (done/cancelled), players off the roster, and already-confirmed players are all rejected (returns false, no side effects).
    // after a successful adjudication the existing periodic redrive re-sends 958 using the new intent (same settlement ID; Base's dedup loop is the
    // backstop against double crediting) — repair does not bypass the auto surface. false = no recovery record surface / no such record /
    // terminal / off-roster / already confirmed.
    [[nodiscard]] bool adjudicate_settlement_score(std::uint64_t settlement_id,
                                                  std::uint64_t player_id,
                                                  std::int64_t score);

    // Restart load: squad credentials in the credential directory → pending restore marks (the next admission for that squad backfills
    // the new ledger and rewrites the credential — replay cannot double credit); returns the number loaded. Files are not deleted here:
    // rewrite happens in launch, reclamation in terminal teardown; a crash in between still leaves the credential on disk.
    std::size_t ingest_restored_credentials();
    // Explicit reward entry (host reward table / transitional direct-test surface): idempotent credit of a single entry.
    SettlementLedger::ApplyError credit_settlement(std::uint64_t party_id,
                                                   std::uint64_t player_id,
                                                   std::int64_t score);
    // Backfill: retry all uncredited entries of the instance; returns the number of players credited this time.
    std::size_t retry_settlement(std::uint64_t party_id);
    // Restore surface: backfill credited markers from durable traces (prevents double crediting on restart replay).
    void restore_settlement(std::uint64_t party_id,
                            const std::vector<std::uint64_t>& applied_players);
    // Settlement state query; returns nullopt when unbound (or no account opened).
    [[nodiscard]] std::optional<SettlementLedger::Snapshot> settlement(
        std::uint64_t party_id) const;

    // ---- post-settlement close-out (P2: evict players, reject late input, release and destroy) ----
    // Close-out is allowed only once in settlement (from Finishing): evict players per the admission roster → advance settlement
    // (Finishing→Rewarding→Draining→Destroyed) → release (terminal double reclaim:
    // entities/AOI/temporary Scene go with the Scene release; script/quest leftovers are destroyed by the host via the closing
    // hook) → clear binding/gameplay/settlement books. Returns false during gameplay or with no binding.
    bool dismiss(std::uint64_t party_id);

    // ---- lifecycle hook wiring ----
    void set_instance_started(InstanceStartedFn fn);
    void set_instance_closing(InstanceClosingFn fn);

    // Only terminal (Destroyed) Instances can be released; the local World synchronously destroys the Instance and its
    // temporary Scene (reusing the World's terminal double reclaim), returning both the capacity slot and the squad binding.
    // Non-terminal/unknown id returns false. Actual reclamation on remote Worlds is wired up in a later cross-process item.
    bool release(std::uint64_t instance_id);

    // ---- queries ----
    [[nodiscard]] const ActiveSquadInstance* find_by_party(std::uint64_t party_id) const noexcept;
    [[nodiscard]] const ActiveSquadInstance* find_by_instance(
        std::uint64_t instance_id) const noexcept;
    // Active binding snapshot (host per-tick driving surface: used for tick advancement and settlement close-out traversal).
    [[nodiscard]] std::vector<ActiveSquadInstance> activeBindings() const;
    [[nodiscard]] std::size_t active_count() const noexcept;
    [[nodiscard]] std::size_t used_capacity(std::uint32_t world_id) const noexcept;

private:
    // Gameplay-phase bookkeeping (keyed by instance_id, cleared together with the binding).
    struct GameplayState {
        GameplayGoal goal{};
        bool goal_set = false;
        std::uint64_t goal_base_ticks = 0;  // gameplay clock at goal-setting time
        std::uint64_t spawned = 0;
        std::uint64_t defeated = 0;
        bool timed_out = false;
        bool all_exited = false;  // all members exited during Running (failure verdict)
        bool goal_met = false;    // goal completion verdict satisfied (finish on the next tick — let accepted
                                  // kills' scores enter the battle input stream before settling)
        std::vector<apollo::game::core::EntityId> monsters;  // living monsters
        // Battle inputs from accepted kills (opcode 1 = attack hit), fed into the
        // battle input stream on the next tick (Instance::tick(delta, inputs)) — kill-to-score settlement
        // goes entirely through the normal battle path; the ledger side opens no separate score source.
        std::vector<apollo::game::battle::BattleInput> pending_battle_inputs;
    };

    LaunchError validate(const LaunchRequest& request,
                         std::vector<std::uint64_t>& members) const;
    // Common gameplay guard: binding exists → local → Running. Reject if any check fails.
    GameplayError resolve_running(std::uint64_t party_id,
                                  const ActiveSquadInstance** binding,
                                  apollo::game::world::Instance** instance);
    // Failure path (cancel): nobody can continue during Running — enter the settlement phase with no success reward.
    void fail_running(const ActiveSquadInstance& binding,
                      apollo::game::world::Instance* instance);
    // Shared close-out tail: evict from roster → advance the terminal chain → double reclaim (closing hook runs in release).
    bool evict_and_release(const ActiveSquadInstance& binding);
    // World selection: prefer a local slot; otherwise take the first free slot in ascending world_id order (deterministic).
    [[nodiscard]] std::optional<std::uint32_t> pick_world() const;
    void erase_binding(std::unordered_map<std::uint64_t, ActiveSquadInstance>::iterator it);

    apollo::game::social::PartyManager& parties_;
    apollo::game::world::World* local_world_;
    std::uint32_t local_world_id_;
    std::size_t max_squad_size_ = apollo::game::social::Party::kMaxMembers;
    MemberOnlineFn member_online_;
    RemoteSpawnFn remote_spawner_;
    InstanceStartedFn instance_started_;
    InstanceClosingFn instance_closing_;
    SettlementLedger::BusinessSink business_sink_;
    // L132 settlement ID salt (settlement_id.hpp contract); 0 = unwired = legacy contract:
    // use instance_id directly.
    std::uint64_t settlement_id_salt_ = 0;
    std::unique_ptr<SettlementCredentialStore> credential_store_;
    // D13 settlement recovery record (durable surface for the unique intent record); nullptr when unwired.
    std::unique_ptr<SettlementRecordStore> record_store_;
    // time of the last actual disk-scan redrive (cadence baseline for periodic redrive); nullopt = never scanned
    // (the first tick may scan — no cross-restart cadence memory; rescan as soon as the Base link recovers).
    std::optional<std::chrono::steady_clock::time_point> last_redrive_;
    // D11 entry-admission credential surface (issued at admission + redeemed at entry); nullptr when disabled.
    std::unique_ptr<AdmissionCredentialFace> admission_credential_face_;
    // Issuer=Base switch (acceptance-reroute batch): true = launch skips self-issue; credentials arrive over the wire.
    bool wire_issued_credentials_ = false;

    struct WorldSlot {
        std::size_t max_instances = 0;
        std::size_t used = 0;
    };
    std::map<std::uint32_t, WorldSlot> worlds_;

    std::unordered_map<std::uint64_t, ActiveSquadInstance> active_;  // instance_id → binding
    std::unordered_map<std::uint64_t, std::uint64_t> party_to_instance_;
    std::unordered_map<std::uint64_t, GameplayState> gameplay_;  // instance_id → gameplay bookkeeping
    // unique_ptr keeps addresses stable: battle holds an observing pointer to the ledger across ticks.
    std::unordered_map<std::uint64_t, std::unique_ptr<SettlementLedger>> settlements_;
    // Pending restore marks loaded at restart (squad → player → score): consumed when launch backfills the new ledger;
    // credentials are rewritten at launch close-out (not at ingest).
    std::unordered_map<std::uint64_t, std::unordered_map<std::uint64_t, std::int64_t>>
        pending_restore_marks_;
    std::unordered_set<std::uint64_t> busy_members_;
    std::atomic<bool> drain_{false};  // drain gate (set by the host's owning thread; checked by launch)
    std::uint64_t name_seq_ = 0;
    std::uint64_t monster_seq_ = 0;  // ID allocator for instance monster entities (Scene-private, globally increasing)
};

} // namespace squad_instance
