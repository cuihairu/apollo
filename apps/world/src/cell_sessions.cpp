#include "world_app/cell_app.hpp"
#include "player_store/business_wire.hpp"
#include "player_store/store_dial.hpp"
#include "apollo/core/log/log_manager.h"
#include "apollo/net/linktrace/span_emitter.hpp"
#include "apollo/protocol/messages.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/game/world/instance.hpp"
#include "apollo/game/world/scene.hpp"
#include "apollo/game/world/scene_transfer.hpp"
#include "apollo/script/script_runtime.hpp"
#include "apollo_contract.h"
#include <algorithm>
#include <fstream>
#include <optional>
#include <stdexcept>

#include "cell_app_detail.hpp"

namespace world_app {

namespace protocol = apollo::protocol;

namespace {

// Log outlet alias carried over in this TU (LAY-001 split face; single definition in cell_app.cpp)
apollo::core::log::Logger& worldLog() {
    return cell_detail::world_log();
}

} // namespace

void CellApp::attachPlayerWorldSession(
    protocol::SessionID session_id,
    protocol::PlayerID player_id_raw,
    EntityID entity_id,
    const Position& position,
    std::uint64_t space_id) {
    ensureDefaultScene();

    // Strong typing (P0-2): player identity and entity identity are separated at the type
    // level - old code passed entity_id directly as player_id (find_by_player/attach took the
    // same number for all three params), invisible to the compiler.
    const auto player_id = apollo::game::core::PlayerId(player_id_raw);
    const auto avatar_entity_id = apollo::game::core::EntityId(entity_id);

    auto session = worldSessionManager_->find_session(session_id);
    // Session-id reuse (gateway restart returns to base address and resends old ids): the same id
    // now belongs to another player - first take the old owner's Avatar out of scene/instance
    // (after the row is dropped, find_by_player can no longer find it when the old owner logs in
    // again, so the existing supersede-and-leave path cannot run, and a stranded Avatar would be
    // permanently refused by Scene::enter), then reset to null and rebuild (create_session drops
    // the old row on collision and reassigns this id to the new player).
    if (session && session->player_id() != player_id) {
        const auto old_avatar = session->avatar_entity_id();
        if (old_avatar.is_valid()) {
            if (auto* old_scene = find_scene_by_entity(old_avatar.value())) {
                old_scene->leave(session->player_id());
                if (auto* old_instance = world_->find_instance_by_scene(old_scene->scene_id())) {
                    old_instance->leave(session->player_id());
                }
            }
        }
        session = nullptr;
    }
    if (!session) {
        // Supersede (D10 case 4 sole data writer): the same player is already bound to another
        // session id = relogin takeover - remember the old session first to locate the scene
        // holding its old Avatar (create_session then revokes the old session and marks it Closed;
        // simulated input/settlement on the old session id no longer resolve to the player), then
        // take the old Avatar out of the old scene so the new Avatar can enter (Scene::enter
        // refuses duplicate players, and without leaving, the new session would be stuck outside).
        const auto superseded = worldSessionManager_->find_by_player(player_id);
        session = worldSessionManager_->create_session(session_id, player_id);
        if (superseded && superseded->session_id() != session_id) {
            if (auto* old_scene = find_scene_by_entity(superseded->avatar_entity_id().value())) {
                old_scene->leave(player_id);
                if (auto* old_instance = world_->find_instance_by_scene(old_scene->scene_id())) {
                    old_instance->leave(player_id);
                }
            }
        }
    }

    // L99: session landing is resolved via the space route (unknown spaces fall back to the default
    // scene); the instance is reverse-looked-up by the landing scene - a space with no instance
    // binds 0 (a persistent open Space can exist without a temporary Instance).
    const bool known_space = spaceToScene_.find(space_id) != spaceToScene_.end();
    const auto effective_space = known_space ? space_id : defaultSpaceId_;
    const auto scene_id = resolve_scene_id(space_id);
    auto* scene = world_->find_scene(scene_id);
    auto* instance = scene != nullptr ? world_->find_instance_by_scene(scene_id) : nullptr;

    // create Avatar + scene.enter / instance.enter (P0-3 task spec §27 API path: the Scene owns the
    // Avatar (born on scene entry / dies on scene exit); the gameplay side uses instance.enter).
    auto avatar = std::make_shared<apollo::game::cell::Avatar>(player_id, avatar_entity_id);
    if (scene != nullptr) {
        scene->enter(avatar, {position.x, position.y, position.z});
    }
    if (instance != nullptr) {
        instance->enter(player_id);
    }

    session->assign_world(worldId_);
    session->assign_map_instance(instance != nullptr ? instance->id() : 0);
    // P0-2: space and instance are separate - space carries an independent id (old code used the
    // map instance number as the space number too). After P0-3 split SceneDescriptor, the scene
    // provides it. L99: the registered space is the actual landing space (unknown spaces fall back
    // to default, the same contract as resolve_scene_id).
    session->assign_space(effective_space);
    session->bind_avatar(avatar_entity_id);
    session->set_route_version(session->route_version() + 1);
    session->set_state(apollo::game::world::WorldSessionState::Entering);
    // Entering -> Active (resume accepts only this predecessor state; Closed/Leaving are refused -
    // an observable face for wiring anomalies, not silently swallowed).
    if (!session->resume()) {
        worldLog().warning("world session resume rejected for session "
                    + std::to_string(session_id));
    }
}

void CellApp::detachPlayerWorldSession(protocol::SessionID session_id, EntityID entity_id) {
    auto session = worldSessionManager_->find_session(session_id);
    if (!session) {
        // With no session id, reverse-look-up by player identity (P0-2/P0-3: locate the player id
        // through the Scene's Avatar container by entity id, then find the session by player; no
        // longer passing the entity id as the player id).
        // L99: the landing scene is reverse-looked-up from where the entity actually is (no longer
        // assuming the default scene after multi-space).
        if (auto* scene = find_scene_by_entity(entity_id)) {
            const auto avatar_entity_id = apollo::game::core::EntityId(entity_id);
            for (const auto& player_id : scene->avatars()) {
                const auto avatar = scene->get_avatar(player_id);
                if (avatar && avatar->entity_id() == avatar_entity_id) {
                    session = worldSessionManager_->find_by_player(player_id);
                    break;
                }
            }
        }
    }

    if (!session) {
        return;
    }

    // Dies on scene exit: scene.leave detaches the Avatar and removes it from AOI (the object is
    // released with the shared_ptr - the scene is the sole owner; player-object-model §3 "dies on
    // scene exit").
    // L99: the landing scene/instance is reverse-looked-up from where the entity actually is (no
    // longer assuming the default scene after multi-space).
    const auto player_id = session->player_id();
    auto* scene = find_scene_by_entity(entity_id);
    if (scene == nullptr) {
        // when the entity id is missing or stale, reverse-look-up the landing scene by player id
        for (apollo::game::world::Scene* candidate : world_->scenes()) {
            if (candidate != nullptr && candidate->get_avatar(player_id) != nullptr) {
                scene = candidate;
                break;
            }
        }
    }
    if (scene != nullptr) {
        scene->leave(player_id);
        if (auto* instance = world_->find_instance_by_scene(scene->scene_id())) {
            instance->leave(player_id);
        }
    }

    worldSessionManager_->suspend_session(session->session_id());
    worldSessionManager_->close_session(session->session_id());
    // Two-stage close out (P0-4): explicitly finalize after the observable Leaving window
    // (Closed terminal state, remove from both indices); kernel-side logout has no delayed cleanup
    // face, so finalize happens within the window.
    worldSessionManager_->finalize_session(session->session_id());
}

} // namespace world_app
