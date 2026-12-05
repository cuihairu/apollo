#pragma once

// cell execution kernel (L98 first slice: execution/management split).
//
// Intended responsibility (todo P2 L98): the simulation loop, WorldHost/Scene/
// Avatar, AOI, combat and Lua all migrate to the execution side - this type is
// the sole host of the execution face. The management face (registration/
// topology/capacity/migration orchestration, module delivery, draining, debug
// eval) is not part of this type; the host process (WorldApp, or a future
// standalone cell process shell) drives it through the injection seams.
//
// Transmission seam: the kernel has zero dependency on networking - downstream
// (939 client_deliver) and delayed acks (929 cell_intent_ack) go through
// IM1Egress, the transmission pump and management advance through the
// pre/post-tick hooks; not wired = best-effort landing (same "m1Link_ absent"
// semantics as WorldApp). The kernel can therefore compile bare for tests
// (tests/test_cell_app.cpp compiles only this file + protocol sources).
//
// Thread discipline unchanged (ADR-015(a)): single writer of kernel state = the
// kernel loop thread; onIntent only enqueues, never writes the world;
// accessors (find_scene, script_runtime, etc.) are restricted to kernel thread
// context - the management face runs through the pre/post-tick hooks inside the
// kernel thread (WorldApp's eval/orchestration/draining intake points keep
// running in pump context).

#include "world_app/config.hpp"
#include "world_app/acceptance_queue.hpp"
#include "world_app/squad_wire_records.hpp"
#include "world_app/world_types.hpp"
#include "squad_instance/squad_instance.hpp"
#include "apollo/game/cell/avatar.hpp"
#include "apollo/game/world/world.hpp"
#include "apollo/game/world/world_session_manager.hpp"
#include "apollo/runtime/world_host.hpp"
#include "apollo/core/metrics/metric_registry.h"
#include <lua.hpp>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace apollo::script {
class ScriptRuntime;
struct ScriptFaultEvent;
}

namespace player_store {
class StoreDial;
class SettlementBaseRouter;
}

namespace world_app {

// SceneDescriptor assembly shared by Space declaration/allocation (L100 multi
// Space + L101 allocation face): geometry = global config fields; map asset
// reference = the sole registered asset 1 (the static asset face does not
// invent ids, per-Space assets come with the asset pipeline); name defaults
// back to space-<id>.
apollo::game::world::SceneDescriptor space_descriptor_for(const WorldAppConfig& config,
                                                          std::uint64_t space_id,
                                                          const std::string& name);

// Declared-name lookup (wiring pending for the L100 multi-Space declaration
// face): returns the name when space_id is declared in config.spaces, empty for
// an undeclared/default Space. The allocation (962) application face uses this
// to keep the declared name - a declared Space re-claimed after route removal
// will not silently fall back to the space-<id> default name.
const std::string& declared_space_name(const WorldAppConfig& config,
                                       std::uint64_t space_id);


namespace protocol = apollo::protocol;

// M1 egress seam: the cell kernel depends only on this interface toward the
// transport face - client frame downstream (939 client_deliver), delayed intent
// acks (929 cell_intent_ack) and intake observation counters. WorldApp implements
// it as an adapter over the real M1LinkServer; tests use a stub to collect frames.
class IM1Egress {
public:
    virtual ~IM1Egress() = default;

    // 939 client_deliver: payload = full client wire frame (MessageHeader + body);
    // the gateway routes by session_id without interpreting it.
    virtual void sendClientDeliver(std::uint64_t session_id, std::uint32_t gateway_id,
                                   const std::vector<std::uint8_t>& payload) = 0;

    // 929 cell_intent_ack: correlated by request_id (0 = legacy, not used as a key).
    virtual void sendIntentAck(std::uint64_t request_id, std::int32_t code,
                               const std::string& message) = 0;

    // 972 squad validation request upstream (04 §4.3 acceptance-reroute batch;
    // issuer=Base flag only): the members CSV is the launch roster snapshot in
    // roster order. Default no-op = the seam predates the reroute batch (hosts
    // not yet forwarding it keep the self-sign semantics via the service flag).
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

    // Intake observation counters (source for metrics advance; default 0 = no transport face).
    virtual std::uint64_t receivedIntents() const { return 0; }
    virtual std::uint64_t rejectedFrames() const { return 0; }
};

// Cell execution kernel: full ownership of the simulation domain + acceptance
// queue (ADR-016) + tick-boundary consumption (ADR-015(a)) + delayed acks
// (ADR-017).
class CellApp {
public:
    explicit CellApp(const WorldAppConfig& config);
    ~CellApp();

    // ---- injection seams (wired before start; unset = best-effort) ----
    void set_egress(IM1Egress* egress) { egress_ = egress; }
    // Pre-tick hook: the transmission pump (WorldApp = m1Link_->pump(now_ms)).
    // now_ms = monotonic milliseconds.
    void set_pre_tick(std::function<void(std::uint64_t now_ms)> hook) {
        preTick_ = std::move(hook);
    }
    // Post-tick hook: management advance (WorldApp = the three drivers: draining,
    // eval accounting, module orchestration). delta_seconds = this tick's
    // duration (seconds), same value as driveSquadGameplay.
    void set_post_tick(std::function<void(double delta_seconds)> hook) {
        postTick_ = std::move(hook);
    }
    // Fault observation seam: cold-path event face wired into the kernel
    // ScriptRuntime (call before start; read-only bypass, does not alter
    // simulation behavior).
    void set_fault_sink(
        std::function<void(const apollo::script::ScriptFaultEvent&)> hook) {
        faultSink_ = std::move(hook);
    }

    // ---- lifecycle ----
    void start();
    void stop();
    bool isRunning() const { return running_; }

    // ---- control-plane disconnection freeze face (L101 disconnection policy
    // slice, §4 disconnection policy) ----
    // Freeze = stop simulation advance at tick boundaries (intent consumption,
    // script re-attachment, worldHost tick and gameplay tick pause; accepted
    // intents stay queued in order) + close the intake gate (new input is
    // rejected with 2001 = IO layer stops new intake). Pre/post-tick hooks and
    // the transport pump keep running - the link must stay alive to hear the
    // World re-check. Unfreeze only follows an accepted 961 re-check (restoring
    // the connection alone does not unfreeze - no self-unfreeze); the gate
    // reopens with the unfreeze (only while running; stop semantics are not
    // affected by freezing, tail sweep still clears the queue).
    // Call context: pre-tick pump context (= kernel thread, registered client
    // listener) or a test thread (atomic visibility).
    void set_frozen(bool frozen);
    bool frozen() const { return frozen_.load(std::memory_order_acquire); }

    // ---- intake face ----
    // M1 intent intake point (pump thread = kernel thread): submitIntent
    // adjudication + immediate rejection ack (2101 at cap / 2001 while in
    // maintenance gate); a successful intake sends no reply, the ack is carried
    // back by request_id after tick-boundary consumption (ADR-017).
    void onIntent(IntentEnvelope intent);

    // Intake adjudication (shared by the M1 face and tests): maintenance gate
    // closed / rejected at cap = false.
    bool submitIntent(IntentEnvelope intent);

    // Pending intents (observation/test face: for tick-boundary drain assertions).
    std::size_t pendingIntentCount() const { return acceptanceQueue_.size(); }

    // Intent intake queue capacity (normalizing denominator for registration
    // face load reports; immutable after construction, safe for cross-thread
    // reads). 0 = capacity not configured (host reporting treats it as empty).
    std::size_t intentQueueCap() const { return acceptanceQueue_.cap(); }

    // Intent source session -> player id (0 = unknown session). Read-only reverse
    // lookup on the mutex-protected session table, cross-thread safe; used for
    // intake single-writer discipline assertions.
    std::uint64_t resolveIntentPlayer(std::uint64_t session_id) const;

    // ---- kernel-thread-context accessors (management face consumes via
    // pre/post-tick hooks inside the kernel thread; holding a pointer across
    // threads violates single-writer discipline) ----
    apollo::game::world::Scene* find_scene(std::uint64_t scene_id);
    std::uint64_t default_scene_id() const { return defaultSceneId_; }

    // ---- L108 ID domain observation face: executor process identity and cell
    // partition identity are separate ----
    // Executor process identity = the logical cell ID this process configures
    // and self-reports to World (config.cellId; 0 under the standalone manager
    // form = not registered). World only adjudicates and echoes it, never
    // allocates another. The cell partition ID is today degenerate = scene id
    // (one full-extent Cell per Space, real table mapping via spaceToScene_);
    // cross-Space splitting comes with the registration/topology batch - the
    // two domains are never conflated, and neither equals the Space ID.
    CellExecutorId executor_id() const { return config_.cellId; }
    CellPartitionId partition_id_of_space(std::uint64_t space_id) const {
        // Unknown spaces fall back to the default scene's partition
        // (resolve_scene_id semantics) - the observation face conflates
        // "unregistered space" with "default partition"; observation only,
        // never a holding predicate;
        return resolve_scene_id(space_id);
    }

    // ---- Space <-> Scene mapping face (L99 first slice) ----
    // Contract (docs/design/bigworld-apollo-mapping §2/§6): Space corresponds to
    // the spatial semantics of the existing Scene, no redundant container is
    // stacked on it; space_id is the kernel routing key (spaceToScene_), while
    // scene_id is allocated by world with an increasing counter - the two numeric
    // domains are independent, and the mapping is a real table, not an identity
    // alias. Three separate ID domains: space id = routing key; cell partition id
    // today degenerates to scene id (one full-extent Cell per Space, cross-Space
    // splitting comes with the L101/L102 registration batch); executor process
    // identity = config.cellId (self-reported by the executor, not allocated by
    // World). add_space must be called in kernel thread / pre-start registration
    // window (same timing as the ctor); returns the target scene id (0 =
    // creation failed). Repeated spaces idempotently return the existing scene.
    std::uint64_t add_space(std::uint64_t space_id,
                            const apollo::game::world::SceneDescriptor& descriptor);
    // Revocation face (L108 reclaim slice, same kernel-thread constraint as
    // add_space): when World notifies handover via 962 with ready=0, remove the
    // route and destroy the already-empty scene. Returns the removed scene id;
    // 0 = not removed - the default Space cannot be revoked, unknown spaces are
    // idempotent, and an occupied Space (avatar_count > 0) is rejected and keeps
    // its route (draining/migration linkage in a later batch).
    std::uint64_t remove_space(std::uint64_t space_id);
    // Revoke-pending retry face (L108 occupancy linkage slice):
    // request_space_revoke accepts across threads and only enqueues (on the
    // mutex-protected table, never reading kernel state - the submitIntent
    // discipline; the default Space and a duplicate pending revoke are rejected
    // with false), consumed at the gameLoop tick boundary (kernel thread
    // single writer) - a revoke rejected due to occupancy is retried every tick
    // until it is vacated. cancel_space_revoke lets World cancel a stale pending
    // revoke upon re-claim (latest World view wins); repeated cancels are no-ops.
    bool request_space_revoke(std::uint64_t space_id);
    void cancel_space_revoke(std::uint64_t space_id);
    // Pending-revoke count (atomic observation face, cross-thread safe)
    std::size_t pending_revoke_count() const {
        return pendingRevokes_.load(std::memory_order_acquire);
    }
    // Remote-destroy receipt queue (L134 two-cell reclaim confirmation batch):
    // the kernel thread enqueues when a revoke retry succeeds in vacating
    // (remove_space really destroys the scene); the host takes them at the tick
    // boundary (kernel thread context) and sends 969 to World one by one over
    // the registration connection - receipts are not sent directly by the
    // kernel (CellApp holds no registration client, same host-assumes
    // responsibility discipline as the egress seam). A revoke rejected due to
    // occupancy is not enqueued (not yet destroyed); replaying the same space
    // does not enqueue again (dedup on the intake face).
    std::vector<std::uint64_t> takeCompletedReclaims();
    std::size_t completed_reclaim_count() const;
    // Route lookup (same kernel-thread-context constraint as default_scene_id;
    // unknown spaces fall back to default)
    std::uint64_t scene_id_of_space(std::uint64_t space_id) const {
        return resolve_scene_id(space_id);
    }
    // Route-existence lookup (same kernel-thread-context constraint as
    // scene_id_of_space): only a hit in this table, no fallback to default -
    // the revocation face's "really holds it" predicate (the 962 full-pool view
    // is pushed to every registered cell; a cell that never claimed a Space must
    // not add another party's ownership into its pending-revoke table).
    bool hosts_space(std::uint64_t space_id) const {
        return spaceToScene_.find(space_id) != spaceToScene_.end();
    }
    std::size_t space_count() const { return spaceToScene_.size(); }
    // The Space the player is currently in (L135/D15 explicit scene-transfer
    // real-link observation face): the Avatar's scene attachment is the sole
    // authority (the session space field of scene_transfer is only a routing
    // projection, not back-inferred here) - reverse-lookup has_avatar per scene,
    // then reverse-lookup the space via spaceToScene_. Same kernel-thread-context
    // constraint as find_scene (reading the scene table across threads is a data
    // race); the host samples at the tick boundary and exposes it over its own
    // publish face for test threads. 0 = not registered / in the default Space
    // (no route registered, spaceToScene_ has no matching scene).
    std::uint64_t space_of_player(std::uint64_t player_id) const;

    squad_instance::SquadInstanceService* squadInstanceService() noexcept {
        return squadInstanceService_.get();
    }
    // Squad validation relay intake (04 §4.3 acceptance-reroute batch; the host
    // wires the registration client's 973/976 listeners here — callbacks fire in
    // the pre-tick pump context = kernel thread, the same single-writer domain as
    // the squad service): 973 closes out the launch-pending entry (rejected =
    // counted, no credentials will arrive for that request), 976 enters the wire
    // credential into the admission face verbatim. Unknown request id / duplicate
    // credential id = counted drop.
    void onSquadValidationReply(const SquadValidationReplyRecord& record);
    void onSquadCredential(const SquadCredentialRecord& record);
    // Relay observation counters (atomic read; the e2e asserts arrival through
    // these + the enter verdicts).
    std::size_t squad_validations_sent() const {
        return squadValidationsSent_.load(std::memory_order_acquire);
    }
    std::size_t squad_credentials_ingested() const {
        return squadCredentialsIngested_.load(std::memory_order_acquire);
    }
    std::size_t squad_validation_rejections() const {
        return squadValidationRejections_.load(std::memory_order_acquire);
    }
    // Settlement recovery periodic redrive call count (wiring observation face,
    // atomic read).
    std::size_t settlementRedriveCalls() const {
        return settlementRedriveCalls_.load(std::memory_order_acquire);
    }
    // Script host (management-face use only: module orchestration target / version
    // query). scripting-lua §2: one state, one logical thread - the pointer may
    // only be read by the kernel thread.
    apollo::script::ScriptRuntime* script_runtime() noexcept { return script_.get(); }

private:
    // ---- intent execution (tick boundary, kernel thread) ----
    std::vector<uint8_t> handleCellCreateEntity(const std::vector<uint8_t>& request);
    std::vector<uint8_t> handleCellDestroyEntity(const std::vector<uint8_t>& request);
    std::vector<uint8_t> handleCellEntityMove(const std::vector<uint8_t>& request);
    std::vector<uint8_t> handleCellCrossBorder(const std::vector<uint8_t>& request);
    std::vector<uint8_t> handleCombatSkillCast(const std::vector<uint8_t>& request);
    std::vector<uint8_t> handlePartyCreate(const std::vector<uint8_t>& request);
    std::vector<uint8_t> handlePartyJoin(const std::vector<uint8_t>& request);
    std::vector<uint8_t> handlePartyLeave(const std::vector<uint8_t>& request);
    std::vector<uint8_t> handleSquadLaunch(const std::vector<uint8_t>& request);
    std::vector<uint8_t> handleSquadEnter(const std::vector<uint8_t>& request);
    std::vector<uint8_t> handleSquadStart(const std::vector<uint8_t>& request);
    std::vector<uint8_t> handleSquadKill(const std::vector<uint8_t>& request);

    void executeIntent(const IntentEnvelope& intent);
    void drainAcceptanceQueue();
    void gameLoop();

    // Script host wiring / world module injection / contract-routed Lua dispatch
    // (L51 consumption-end face)
    void attach_script_to_scenes();
    void register_world_module();
    static int lua_world_broadcast_viewers(lua_State* L);
    static int lua_world_push_session(lua_State* L);
    void dispatch_script_intent(const IntentEnvelope& intent);

    // Downstream face (via the egress seam; unwired = best-effort landing)
    void deliverToClient(std::uint64_t session_id, const std::vector<uint8_t>& frame);
    void deliverPartyResult(std::uint64_t session_id, std::int32_t op, std::int32_t code,
                            std::uint64_t party_id);
    void deliverSquadResult(std::uint64_t session_id, std::int32_t op, std::int32_t code,
                            const squad_instance::ActiveSquadInstance* binding);
    void deliverSquadStateToParty(std::uint64_t party_id);
    void driveSquadGameplay(double delta_seconds);
    // Pending-revoke retry (tick boundary, kernel thread - see request_space_revoke note)
    void drainPendingRevokes();
    // Settlement recovery periodic redrive (D13 #1 retry cadence, tick boundary
    // kernel thread): outstanding pending records are redriven on the
    // config.settlementRedriveMs cadence - records that found Base unreachable
    // during the startup scan no longer depend on a restart to be reconciled.
    // While the Base link is not up (dial peerUp=false), skip without advancing
    // the cadence (don't stall the tick).
    void driveSettlementRedrive();

    // Delayed ack egress (929; silent when request_id = 0). Via the egress seam.
    void sendAck(std::uint64_t request_id, std::int32_t code, const std::string& message);

    void broadcastToViewers(EntityID entity_id, const std::vector<uint8_t>& message);
    apollo::game::world::Scene* find_scene_by_entity(EntityID entity_id);
    std::uint64_t session_of_entity(EntityID entity_id,
                                    apollo::game::world::Scene* scene) const;
    std::uint64_t resolve_scene_id(std::uint64_t space_id) const;

    void ensureDefaultScene();
    // Session landing spot for a space_id: enter the scene after route
    // resolution (unknown spaces fall back to default); the instance binding is
    // reverse-looked-up from the landing scene (spaces without an instance bind
    // 0 - a Space may have no ephemeral Instance).
    void attachPlayerWorldSession(protocol::SessionID session_id, protocol::PlayerID player_id,
                                  EntityID entity_id, const Position& position,
                                  std::uint64_t space_id);
    void detachPlayerWorldSession(protocol::SessionID session_id, EntityID entity_id);

    void record_metrics(std::int64_t elapsed_ms);
    std::chrono::milliseconds tickInterval() const;

    WorldAppConfig config_;
    // Squad instance intake face (P2): PartyManager + intake service
    apollo::game::social::PartyManager squadParties_;
    std::unique_ptr<squad_instance::SquadInstanceService> squadInstanceService_;
    // Zone world container (P0-3): create_scene / create_instance / scene.enter paths
    std::unique_ptr<apollo::game::world::World> world_;
    std::shared_ptr<apollo::game::world::WorldSessionManager> worldSessionManager_;
    std::shared_ptr<apollo::runtime::WorldHost> worldHost_;

    // Injection seams (wired by the host)
    IM1Egress* egress_ = nullptr;
    std::function<void(std::uint64_t now_ms)> preTick_;
    std::function<void(double delta_seconds)> postTick_;

    // Base business-face dialer (P1 settlement migration; the complete type is
    // available at the destructor site)
    std::unique_ptr<player_store::StoreDial> baseBusinessDial_;
    // Per-Base settlement routing (D12 partial-success slice with multiple Bases
    // in one zone): resolve each player's owning Base endpoint from 918 and dial
    // 958 per player; no directory configured = single-Base backstop (zero
    // semantic regression).
    std::unique_ptr<player_store::SettlementBaseRouter> baseBusinessRouter_;
    // Business intake correlation id (exclusive to the kernel-thread settlement
    // segment)
    std::uint64_t businessSeq_{0};
    // Script host (scripting-lua §2: one state, one logical thread - lives and
    // dies with the kernel thread)
    std::unique_ptr<apollo::script::ScriptRuntime> script_;
    std::function<void(const apollo::script::ScriptFaultEvent&)> faultSink_;

    std::atomic<bool> running_{false};
    // Intake face (ADR-016/017): accepting_=false means the maintenance gate
    AcceptanceQueue acceptanceQueue_;
    std::atomic<bool> accepting_{false};
    // Freeze face (L101 disconnection policy): true = simulation advance paused
    // + intake gate closed (see set_frozen)
    std::atomic<bool> frozen_{false};
    std::uint32_t worldId_ = 1;
    std::uint64_t defaultSceneId_ = 0;
    // Party id issuance (contract 23 semantics: party_id is allocated by the
    // server; exclusive to the kernel thread)
    std::uint64_t nextPartyId_ = 1;
    // Host gameplay content for the squad captain when starting gameplay
    // (skeleton): default target + first wave of monsters
    static constexpr std::uint64_t kHostGoalMonsters = 3;
    static constexpr std::uint64_t kHostGoalTimeoutTicks = 600;
    // Squad validation relay state (acceptance-reroute batch; kernel-thread
    // single writer): 972 correlation ids are cell-monotonic (0 reserved), the
    // pending table keys request_id -> party_id until the 973 verdict closes it.
    std::uint64_t nextSquadValidationId_ = 1;
    std::unordered_map<std::uint64_t, std::uint64_t> pendingSquadValidations_;
    std::atomic<std::size_t> squadValidationsSent_{0};
    std::atomic<std::size_t> squadCredentialsIngested_{0};
    std::atomic<std::size_t> squadValidationRejections_{0};
    apollo::game::world::InstancePtr defaultInstance_;
    std::uint64_t defaultSpaceId_ = 1;
    // space -> scene routing (P1-1 scene-change target resolution)
    std::unordered_map<std::uint64_t, std::uint64_t> spaceToScene_;
    // Pending-revoke retry table (L108 occupancy linkage slice): cross-thread
    // intake enqueue / gameLoop tick-boundary consumption; mutex-protected table
    // + atomic counter as double safeguard (the consumer holds the lock only for
    // table operations and the remove_space call, and remove_space itself never
    // takes this lock - no lock-order inversion).
    std::mutex pendingRevokesMutex_;
    std::unordered_set<std::uint64_t> pendingRevokesSet_;
    std::atomic<std::size_t> pendingRevokes_{0};
    // Settlement recovery periodic redrive call count (D13 retry-cadence wiring
    // observation face): triggered via driveSettlementRedrive on every game tick,
    // atomically incremented on the kernel thread - tests assert that the hook
    // is wired into gameLoop (the redrive logic itself is unit-tested in the
    // service's maybe_redrive_pending).
    std::atomic<std::size_t> settlementRedriveCalls_{0};
    // Vacated-and-destroyed receipts (L134 two-cell reclaim confirmation batch):
    // enqueued on the kernel thread (mutex-protected table), taken by the host at
    // the tick boundary (same discipline as pendingRevokes, but consumed by the
    // host rather than the kernel). mutex is mutable - the read-only observation
    // face completed_reclaim_count also takes the lock.
    mutable std::mutex completedReclaimsMutex_;
    std::vector<std::uint64_t> completedReclaims_;

    // metrics admin channel counter face (last_* are absolute values - shadow
    // readings for Counter delta advance; exclusive to the kernel thread)
    apollo::core::metrics::Counter& cellTicksTotal_{
        apollo::core::metrics::MetricRegistry::instance().counter("world_ticks_total")};
    apollo::core::metrics::Counter& cellIntentsReceivedTotal_{
        apollo::core::metrics::MetricRegistry::instance().counter("world_intents_received_total")};
    apollo::core::metrics::Counter& cellFramesRejectedTotal_{
        apollo::core::metrics::MetricRegistry::instance().counter("world_frames_rejected_total")};
    std::uint64_t lastIntentsReceived_{0};
    std::uint64_t lastFramesRejected_{0};

    std::thread gameThread_;
};

} // namespace world_app
