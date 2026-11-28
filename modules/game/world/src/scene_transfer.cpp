#include "apollo/game/world/scene_transfer.hpp"

#include "apollo/game/cell/avatar.hpp"
#include "apollo/game/world/instance.hpp"
#include "apollo/game/world/scene.hpp"

#include <string_view>

namespace apollo::game::world {

namespace {

// Session -> source scene lookup: the Avatar's scene attachment is the sole
// authority (maintained by Scene::enter -> attach_scene); the session's
// space/instance fields are only a routing projection and are not reverse-
// inferred here.
Scene* find_session_scene(World& world, const WorldSession& session) {
    for (Scene* scene : world.scenes()) {
        if (scene != nullptr && scene->has_avatar(session.player_id())) {
            return scene;
        }
    }
    return nullptr;
}

} // namespace

std::string_view to_string(SceneTransferResult result) {
    switch (result) {
    case SceneTransferResult::Ok:
        return "Ok";
    case SceneTransferResult::UnknownSession:
        return "UnknownSession";
    case SceneTransferResult::RejectedByState:
        return "RejectedByState";
    case SceneTransferResult::PrepareFailed:
        return "PrepareFailed";
    case SceneTransferResult::AttachFailed:
        return "AttachFailed";
    case SceneTransferResult::RollbackFailed:
        return "RollbackFailed";
    case SceneTransferResult::CommitInconsistent:
        return "CommitInconsistent";
    }
    return "Unknown";
}

std::string_view to_string(SceneMigrationStep step) {
    switch (step) {
    case SceneMigrationStep::SourceFreeze:
        return "SourceFreeze";
    case SceneMigrationStep::TargetPrepare:
        return "TargetPrepare";
    case SceneMigrationStep::Commit:
        return "Commit";
    case SceneMigrationStep::RouteProject:
        return "RouteProject";
    case SceneMigrationStep::ActivateAndCleanup:
        return "ActivateAndCleanup";
    }
    return "Unknown";
}

SceneTransferOutcome execute_scene_transfer(World& world,
                                            WorldSessionManager& sessions,
                                            const SceneTransferRequest& request) {
    SceneTransferOutcome outcome;
    outcome.target_scene_id = request.target_scene_id;

    // ---- (1) Prepare: session present, state admitted, target enterable ----
    auto session = sessions.find_by_player(request.player_id);
    if (!session) {
        outcome.result = SceneTransferResult::UnknownSession;
        outcome.failed_at = SceneTransferStep::Prepare;
        return outcome;
    }
    if (session->state() != WorldSessionState::Active) {
        // Admission rejected: only Active may initiate (mid-transfer, suspended,
        // and leaving sessions cannot re-enter)
        outcome.result = SceneTransferResult::RejectedByState;
        outcome.failed_at = SceneTransferStep::Prepare;
        return outcome;
    }

    Scene* source = find_session_scene(world, *session);
    Scene* target = world.find_scene(request.target_scene_id);
    if (target == nullptr || target == source) {
        // Gap 6: reject explicitly when the target scene does not exist (or the
        // transfer would be a no-op within the same scene)
        outcome.result = SceneTransferResult::PrepareFailed;
        outcome.failed_at = SceneTransferStep::Prepare;
        return outcome;
    }
    outcome.source_scene_id = source != nullptr ? source->scene_id() : 0;

    // Target instance admission pre-check (side-effect free; actual entry
    // happens at the attach step)
    Instance* target_instance = world.find_instance_by_scene(request.target_scene_id);
    if (target_instance != nullptr) {
        const auto st = target_instance->state();
        if (st != Instance::State::Waiting && st != Instance::State::Running) {
            outcome.result = SceneTransferResult::PrepareFailed;
            outcome.failed_at = SceneTransferStep::Prepare;
            return outcome;
        }
    }

    // Snapshot before detach (rollback landing spot + projection source)
    const auto avatar_entity_id = session->avatar_entity_id();
    auto old_avatar = source != nullptr ? source->get_avatar(request.player_id) : nullptr;
    const SceneAoi::Vec3 origin = old_avatar != nullptr
        ? SceneAoi::Vec3{old_avatar->position().x, old_avatar->position().y,
                         old_avatar->position().z}
        : SceneAoi::Vec3{};
    Instance* source_instance =
        world.find_instance(session->map_instance_id());

    // ---- (2) begin: session enters an observable TransferringOut window ----
    session = sessions.transfer_session(session->session_id(),
                                        session->world_id(),
                                        target_instance != nullptr ? target_instance->id() : 0,
                                        request.target_scene_id,
                                        false);
    if (!session) {
        outcome.result = SceneTransferResult::RejectedByState;
        outcome.failed_at = SceneTransferStep::BeginSession;
        return outcome;
    }

    // ---- (3) detach: old Avatar destroyed (dies on leaving the scene;
    //          the object is finalized by this flow) ----
    if (source != nullptr) {
        source->leave(request.player_id);
    }
    if (source_instance != nullptr) {
        source_instance->leave(request.player_id);
    }
    old_avatar.reset();  // dies on leaving the scene: drop the reference

    // ---- (4) attach: rebuild the Avatar in the new scene (Avatar projection
    //          + AOI enqueue) ----
    auto avatar = std::make_shared<apollo::game::cell::Avatar>(request.player_id, avatar_entity_id);
    if (request.gameplay_snapshot.has_value()) {
        avatar->project_from(*request.gameplay_snapshot);
    }
    if (!target->enter(avatar, request.landing) ||
        (target_instance != nullptr && !target_instance->enter(request.player_id))) {
        // Gap 3: failure rollback — abort the session and re-enter the source
        // scene at the original landing spot
        outcome.result = SceneTransferResult::AttachFailed;
        outcome.failed_at = SceneTransferStep::Attach;

        if (sessions.abort_transfer(session->session_id()) == nullptr) {
            outcome.result = SceneTransferResult::RollbackFailed;
            return outcome;  // session left dangling: caller must isolate/terminate
        }
        if (source != nullptr) {
            auto restored = std::make_shared<apollo::game::cell::Avatar>(request.player_id, avatar_entity_id);
            if (request.gameplay_snapshot.has_value()) {
                restored->project_from(*request.gameplay_snapshot);
            }
            if (!source->enter(restored, origin)) {
                outcome.result = SceneTransferResult::RollbackFailed;
                return outcome;  // source not recoverable: caller must isolate/terminate
            }
        }
        if (source_instance != nullptr) {
            source_instance->enter(request.player_id);
        }
        return outcome;
    }

    // ---- (5) complete: state sync (pending fields committed) + resume back
    //          to Active ----
    if (sessions.complete_transfer(session->session_id()) == nullptr) {
        // Theoretically unreachable (the session just moved to TransferringOut
        // within this flow); defensive rollback
        outcome.result = SceneTransferResult::RollbackFailed;
        outcome.failed_at = SceneTransferStep::Complete;
        sessions.abort_transfer(session->session_id());
        return outcome;
    }

    outcome.result = SceneTransferResult::Ok;
    return outcome;
}

SceneMigrationOutcome execute_migration_transfer(World& world,
                                                 WorldSessionManager& sessions,
                                                 const SceneTransferRequest& request) {
    SceneMigrationOutcome outcome;
    outcome.target_scene_id = request.target_scene_id;

    const auto confirm = [&outcome](SceneMigrationStep step) {
        outcome.confirmed_steps |= std::uint32_t{1} << static_cast<std::uint32_t>(step);
    };

    // ---- (1) Source freeze: admission checks + runtime capture + Avatar
    //          freeze (no input/damage accepted) ----
    auto session = sessions.find_by_player(request.player_id);
    if (!session) {
        outcome.result = SceneTransferResult::UnknownSession;
        return outcome;
    }
    if (session->state() != WorldSessionState::Active) {
        // Admission rejected: only Active may initiate (mid-transfer, suspended,
        // and leaving sessions cannot re-enter)
        outcome.result = SceneTransferResult::RejectedByState;
        return outcome;
    }

    Scene* source = find_session_scene(world, *session);
    Scene* target = world.find_scene(request.target_scene_id);
    auto source_avatar = source != nullptr ? source->get_avatar(request.player_id) : nullptr;
    if (target == nullptr || target == source || source_avatar == nullptr) {
        // Target absent / same-scene no-op / source has no Avatar (no runtime
        // to capture): reject side-effect free, without silently falling back
        // to reconstruction
        outcome.result = SceneTransferResult::PrepareFailed;
        return outcome;
    }
    outcome.source_scene_id = source->scene_id();

    // Target instance admission pre-check (side-effect free; actual entry
    // happens at the conditional commit step)
    Instance* target_instance = world.find_instance_by_scene(request.target_scene_id);
    if (target_instance != nullptr) {
        const auto st = target_instance->state();
        if (st != Instance::State::Waiting && st != Instance::State::Running) {
            outcome.result = SceneTransferResult::PrepareFailed;
            return outcome;
        }
    }
    Instance* source_instance = world.find_instance(session->map_instance_id());

    const auto runtime = source_avatar->capture_runtime();  // frozen in place before freeze
    source_avatar->freeze();
    confirm(SceneMigrationStep::SourceFreeze);

    // ---- (2) Target pre-activation prepare: rebuild the Avatar (entity ID
    //          unchanged) + seed the runtime state ----
    auto staged = std::make_shared<apollo::game::cell::Avatar>(request.player_id,
                                                               runtime.entity_id);
    if (request.gameplay_snapshot.has_value()) {
        staged->project_from(*request.gameplay_snapshot);  // long-term attributes (snapshot seed values)
    }
    if (!staged->restore_runtime(runtime)) {
        // Unreachable (constructed with the same entity_id); defensive path:
        // unfreeze the source and discard the target
        outcome.result = SceneTransferResult::PrepareFailed;
        outcome.failed_at = SceneMigrationStep::TargetPrepare;
        source_avatar->unfreeze();
        return outcome;
    }
    confirm(SceneMigrationStep::TargetPrepare);

    // ---- (3) Conditional commit: target membership established (scene +
    //          instance) ----
    // Instance semantics follow D15: an instanceless space (a permanently open
    // Space) requires no enter to count as established
    const bool scene_entered = target->enter(staged, request.landing);
    const bool instance_entered =
        scene_entered && (target_instance == nullptr || target_instance->enter(request.player_id));
    if (!scene_entered || !instance_entered) {
        // Cancel (D16 section 3.2, the only action on prepare failure): discard
        // the target, unfreeze the source — the source object never left, so
        // there is no reconstruction (unlike the D15 rollback's snapshot
        // reconstruction path)
        if (scene_entered && !instance_entered) {
            target->leave(request.player_id);  // discard the target (entered the scene but not the instance)
        }
        source_avatar->unfreeze();
        outcome.result = SceneTransferResult::AttachFailed;
        outcome.failed_at = SceneMigrationStep::Commit;
        return outcome;
    }
    confirm(SceneMigrationStep::Commit);
    // Commit point: from here on, completion follows the committed decision;
    // no automatic rollback anymore (D25 activation-period principle)

    // ---- (4) Route projection update: session transfer window + field swap ----
    session = sessions.transfer_session(session->session_id(),
                                        session->world_id(),
                                        target_instance != nullptr ? target_instance->id() : 0,
                                        request.target_scene_id,
                                        false);
    if (!session) {
        // Post-commit failure (defensive): keep target membership, clean up
        // source membership to avoid being registered in both scenes
        outcome.result = SceneTransferResult::CommitInconsistent;
        outcome.failed_at = SceneMigrationStep::RouteProject;
        source->leave(request.player_id);
        if (source_instance != nullptr) {
            source_instance->leave(request.player_id);
        }
        return outcome;
    }
    confirm(SceneMigrationStep::RouteProject);

    // ---- (5) Target activation (complete/resume) and source cleanup
    //          (idempotent) ----
    if (sessions.complete_transfer(session->session_id()) == nullptr) {
        // Theoretically unreachable (the session just moved to TransferringOut
        // within this flow); follow the committed decision: keep the target,
        // still clean up the source, and report the inconsistency (no automatic
        // rollback of a committed migration)
        outcome.result = SceneTransferResult::CommitInconsistent;
        outcome.failed_at = SceneMigrationStep::ActivateAndCleanup;
    }
    source->leave(request.player_id);  // source cleanup (frozen Avatar dequeued and destroyed)
    if (source_instance != nullptr) {
        source_instance->leave(request.player_id);
    }
    confirm(SceneMigrationStep::ActivateAndCleanup);
    if (outcome.result != SceneTransferResult::Ok) {
        return outcome;  // post-commit inconsistency: confirmed step by step up
                         // to source cleanup; caller reconciles
    }
    return outcome;
}

} // namespace apollo::game::world
