#pragma once

#include "apollo/game/core/entity.hpp"
#include "apollo/game/base/gameplay_snapshot.hpp"
#include "apollo/game/world/world.hpp"
#include "apollo/game/world/world_session_manager.hpp"

#include <cstdint>
#include <optional>
#include <string_view>

namespace apollo::game::world {

// Scene Transfer flow module — P1-1, lifecycle section 2.3, closing out the
// six gaps:
//
//   prepare (admission) -> begin (session moves to TransferringOut) ->
//   detach (old Avatar destroyed) -> attach (rebuild the Avatar in the new
//   scene via Avatar projection) -> state sync (session fields confirmed) ->
//   complete (resume back to Active)
//
// Where each of the six gaps lands:
//   1. Admission/rejection — the Prepare stage validates explicitly (session
//      state, target scene existence, target instance state admission), with
//      an observable rejection reason;
//   2. Object projection — detach destroys the old Avatar and attach rebuilds
//      it from the Avatar projection (no more field-by-field copying);
//   3. Failure rollback — on attach failure (duplicate entry etc.) roll back:
//      abort the session and re-enter the source scene at the original
//      landing spot; if the rollback itself fails, report RollbackFailed
//      (a terminal error);
//   4. Disconnect mid-transfer — the session-layer primitive
//      suspend_from_transfer (Transferring -> Suspended suspension window,
//      pending kept); after reconnect it can be confirmed (complete) or
//      rolled back (abort) — see world_session.hpp;
//   5. AOI rebuild — attach goes through Scene::enter (the AOI enqueue
//      happens with it);
//   6. Target absent — prepare rejects explicitly (PrepareFailed); no more
//      silent same-scene shuffling.

// Transfer request (the landing spot is supplied by gameplay/the requester;
// scene-change coordinates do not carry over — volatile state is cleared)
struct SceneTransferRequest {
    apollo::game::core::PlayerId player_id{};
    std::uint64_t target_scene_id = 0;
    SceneAoi::Vec3 landing{};
    // Optional projection source = read-only gameplay snapshot (value
    // semantics): nullopt means no snapshot and the Avatar enters in its
    // factory state. Only snapshot values cross the boundary, never a
    // base::Avatar* pointer (todo L84: using a local Anchor pointer across the
    // boundary to modify player data is forbidden); settlement-style results
    // flowing back to Base one-way are outside this flow.
    std::optional<apollo::game::base::GameplaySnapshot> gameplay_snapshot;
};

// Flow steps (observable failure localization)
enum class SceneTransferStep : std::uint8_t {
    Prepare = 0,
    BeginSession,
    Detach,
    Attach,
    Complete,
};

// Result codes (the observable face of the six-gap close-out)
enum class SceneTransferResult : std::uint8_t {
    Ok = 0,
    UnknownSession,     // session does not exist
    RejectedByState,    // admission rejected: session not Active (cannot
                        // initiate again while transferring/leaving)
    PrepareFailed,      // admission rejected: target scene absent / target
                        // instance state does not admit
    AttachFailed,       // attach failed (already rolled back to the source scene)
    RollbackFailed,     // rollback also failed (source scene unrecoverable) —
                        // the caller must isolate the session
    CommitInconsistent, // post-commit failure per D16/D25: target membership
                        // was committed and stays (no automatic rollback);
                        // the caller reconciles or isolates based on what was
                        // committed
};

std::string_view to_string(SceneTransferResult result);

struct SceneTransferOutcome {
    SceneTransferResult result = SceneTransferResult::Ok;
    SceneTransferStep failed_at = SceneTransferStep::Prepare;
    std::uint64_t source_scene_id = 0;
    std::uint64_t target_scene_id = 0;

    [[nodiscard]] bool ok() const noexcept { return result == SceneTransferResult::Ok; }
};

// Execute a scene transfer: end to end between two scenes in one process
// (World + the session manager are the entire dependency set; the
// cross-process mirror/routing faces wait for P3). On failure it preserves
// the invariant "either land on the target or return to the source scene",
// never left dangling (except RollbackFailed — that terminal state must be
// reported).
SceneTransferOutcome execute_scene_transfer(World& world,
                                            WorldSessionManager& sessions,
                                            const SceneTransferRequest& request);

// ---- D16 migration state machine: full runtime state migrates with the
//      entity + five-step incremental confirmation ----
//
// Differences from execute_scene_transfer (the D15 scene-change primitive:
// leave, rebuild, volatile state cleared):
//   1. Runtime state migrates along — the source freeze captures
//      AvatarRuntimeState (entity ID / HP / input sequence water level) and
//      seeds it into the target; any snapshot only covers long-term
//      attributes, and the runtime state overrides seeded values; landing
//      coordinates remain request-volatile (not migrated).
//   2. Order reversed — the source is cleaned up only after the target is
//      activated (D15 detaches before attaching): before the conditional
//      commit the source object never leaves, so cancelling just unfreezes
//      the source (no rebuild).
//   3. Five-step incremental confirmation — confirmed_steps records each
//      step in a bit, localizing failures by step; after the commit point
//      (target membership established) there is no automatic rollback
//      (D25: complete according to the committed decision).
//
// Persistent commit of the migration ID (D16 section 3.2, persistent commit
// stage) and cross-World coordination (D17) wait for the cross-process batch;
// this entry point is the same-process explicit scene-change migration path,
// and its five-step semantics and confirmation trail are reused by the
// subsequent D20/D21 update rehearsals.
enum class SceneMigrationStep : std::uint8_t {
    SourceFreeze = 0,   // source freeze: admission checks + runtime capture + Avatar freeze
    TargetPrepare,      // target pre-activation prepare: Avatar rebuild + runtime seed (not entered)
    Commit,             // conditional commit: target membership established (no auto rollback after this)
    RouteProject,       // route projection update: session transfer window + field swap
    ActivateAndCleanup, // target activation (complete/resume) + source cleanup (idempotent)
};

std::string_view to_string(SceneMigrationStep step);

struct SceneMigrationOutcome {
    SceneTransferResult result = SceneTransferResult::Ok;
    SceneMigrationStep failed_at = SceneMigrationStep::SourceFreeze;
    std::uint64_t source_scene_id = 0;
    std::uint64_t target_scene_id = 0;
    std::uint32_t confirmed_steps = 0;  // bit i = SceneMigrationStep i confirmed

    [[nodiscard]] bool step_confirmed(SceneMigrationStep step) const noexcept {
        return (confirmed_steps & (std::uint32_t{1} << static_cast<std::uint32_t>(step))) != 0;
    }
    [[nodiscard]] bool ok() const noexcept { return result == SceneTransferResult::Ok; }
};

// Execute a migration: the D16 path for an explicit scene change within one
// process (runtime state migrates along + five-step confirmation).
// Admission/rejection semantics match execute_scene_transfer; additionally it
// rejects "source has no Avatar" (nothing to capture the runtime from,
// PrepareFailed — no silent fallback to reconstruction).
SceneMigrationOutcome execute_migration_transfer(World& world,
                                                 WorldSessionManager& sessions,
                                                 const SceneTransferRequest& request);

} // namespace apollo::game::world
