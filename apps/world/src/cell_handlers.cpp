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

// P1-3: with the Scene owning AOI, the kernel side consumes SceneAoi directly (Vec3 / query surface)
using apollo::game::world::SceneAoi;

namespace {

// Log outlet alias kept in this TU (LAY-001 split surface; single definition in cell_app.cpp)
apollo::core::log::Logger& worldLog() {
    return cell_detail::world_log();
}

// P2-1b: contract enum → Scene entity type string (core::Entity carries type semantics as a string)
const char* entity_type_name(protocol::EntityType type) {
    switch (type) {
        case protocol::EntityType::PLAYER:   return "PLAYER";
        case protocol::EntityType::NPC:      return "NPC";
        case protocol::EntityType::MONSTER:  return "MONSTER";
        case protocol::EntityType::PET:      return "PET";
        default:                             return "UNKNOWN";
    }
}

} // namespace

std::vector<uint8_t> CellApp::handleCellCreateEntity(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());

    auto msg = protocol::MessageCodec::decodeBody<protocol::CellCreateEntity>(bodyData);

    // P2-1b: entity collections belong to the Scene (EntityManager removed). Player entities
    // enter avatars_ via the attach path (AOI follows scene.enter); non-player entities are
    // spawned into entities_ via spawn_entity and driven by on_update through the six-stage
    // Scene::tick. Space routing uses spaceToScene_ (same for cross-border); unknown spaces
    // fall back to the default scene. Position carrying comes with the NPC AOI gameplay batch
    // (currently no readers, so no storage is set up).
    auto* scene = world_->find_scene(resolve_scene_id(msg.spaceId));

    if (scene) {
        if (msg.entityType == protocol::EntityType::PLAYER) {
            // P0-2: converge the dual-id reuse. The message surface (CellCreateEntity) has no
            // separate player_id field yet — a contract defect that P2-3 amends by adding it.
            // On the P0 code side, make identities explicit first:
            //   player identity = the unique player number carried by the create request
            //   (currently derived from the entity id, to be replaced by msg.playerId after
            //   the amendment); entity identity gets its own strong type;
            //   entity_id no longer doubles as session_id.
            const auto session_id = header.sessionId;
            const auto player_id = static_cast<protocol::PlayerID>(msg.entityId);
            // L99: follow the request's landing space (old code ignored msg.spaceId and
            // always landed in the default space)
            attachPlayerWorldSession(session_id, player_id, msg.entityId,
                                     {msg.position.x, msg.position.y, msg.position.z},
                                     msg.spaceId);
        } else {
            // P2-1b: non-player entities join the Scene entity collection (driven by Scene::tick)
            scene->spawn_entity(std::make_shared<apollo::game::core::Entity>(
                apollo::game::core::EntityId(msg.entityId),
                entity_type_name(msg.entityType)));
        }
    }

    // Return an acknowledgement (simplified)
    return {};  // empty response means success
}

std::vector<uint8_t> CellApp::handleCellDestroyEntity(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());

    auto msg = protocol::MessageCodec::decodeBody<protocol::CellDestroyEntity>(bodyData);

    // P1-3: AOI removal is handled by scene.leave on the detach path (the Scene owns AOI)
    detachPlayerWorldSession(header.sessionId, msg.entityId);
    // P2-1b: non-player entities are removed from the Scene entity collection
    // (player entities live in avatars_ and are closed out by detach)
    if (auto* scene = find_scene_by_entity(msg.entityId)) {
        scene->despawn_entity(apollo::game::core::EntityId(msg.entityId));
    }

    return {};  // empty response means success
}

std::vector<uint8_t> CellApp::handleCellEntityMove(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());

    auto msg = protocol::MessageCodec::decodeBody<protocol::CellEntityMove>(bodyData);

    // P1-3 AOI convergence: the Scene-owned SceneAoi follows the move; from P2-1b on,
    // every entity (including non-players, see handleCellCreateEntity) must belong to a
    // Scene — no scene ownership means it does not exist.
    if (auto* scene = find_scene_by_entity(msg.entityId)) {
        const auto entity_id = apollo::game::core::EntityId(msg.entityId);
        scene->aoi().move(entity_id,
                          SceneAoi::Vec3{msg.newPos.x, msg.newPos.y, msg.newPos.z});

        // Broadcast the move to in-view players (viewer-set driven, see broadcastToViewers)
        broadcastToViewers(msg.entityId, request);
    }

    return {};  // empty response means success
}

std::vector<uint8_t> CellApp::handleCellCrossBorder(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());
    auto msg = protocol::MessageCodec::decodeBody<protocol::CellCrossBorder>(bodyData);

    // P1-1 rewrite: use the scene_transfer flow module in place of the old
    // "field copying + instant complete" path (closing six gaps); from D16 on, use the
    // execute_migration_transfer path — full runtime state migrates plus five-step staged
    // confirmation (source freeze → target prepare → conditional commit → route projection →
    // target activation / source cleanup), replacing the D15 departure-and-rebuild path
    // that cleared volatile state.
    const auto route = spaceToScene_.find(static_cast<std::uint64_t>(msg.toSpace));
    if (route == spaceToScene_.end()) {
        // No route for the target space (gap 6 explicit rejection surface;
        // cross-cell transfer comes with the P3 deployment surface)
        return {};
    }

    // Locate the player identity: prefer the session; if missing, reverse-look up by entity
    // id through the Scene's Avatar container (P0-2 strong typing — the entity id is no
    // longer passed as a player id)
    auto session = worldSessionManager_->find_session(header.sessionId);
    apollo::game::core::PlayerId player_id{};
    if (session) {
        player_id = session->player_id();
    } else {
        const auto caster_entity = apollo::game::core::EntityId(msg.entityId);
        for (apollo::game::world::Scene* scene : world_->scenes()) {
            if (scene == nullptr) {
                continue;
            }
            for (const auto& pid : scene->avatars()) {
                const auto avatar = scene->get_avatar(pid);
                if (avatar && avatar->entity_id() == caster_entity) {
                    player_id = pid;
                    break;
                }
            }
            if (player_id.is_valid()) {
                break;
            }
        }
    }
    if (!player_id.is_valid()) {
        return {};
    }

    apollo::game::world::SceneTransferRequest transfer;
    transfer.player_id = player_id;
    transfer.target_scene_id = route->second;
    // Landing point: the position carried by the cross-border request (contract terms —
    // volatile coordinates are not carried over; enter at the requested landing point;
    // the server may authoritatively change it)
    transfer.landing = SceneAoi::Vec3{msg.position.x, msg.position.y, msg.position.z};

    // D16: explicit scene changes take the migration path — the full runtime state moves
    // (entity id / HP / input sequence watermark), with staged confirmation through
    // source freeze → target prepare → conditional commit → route projection →
    // target activation / source cleanup
    const auto outcome =
        apollo::game::world::execute_migration_transfer(*world_, *worldSessionManager_, transfer);
    if (!outcome.ok()) {
        // Rejection / cancellation / post-commit inconsistency surface: at the
        // single-process stage only log observation is available; error delivery comes
        // with the gateway surface (P1-6)
        worldLog().warning("scene migration rejected: player="
                       + std::to_string(player_id.value()) + " target_scene="
                       + std::to_string(transfer.target_scene_id) + " result="
                       + std::string(apollo::game::world::to_string(outcome.result))
                       + " at_step="
                       + std::string(apollo::game::world::to_string(outcome.failed_at)));
    }

    return {};
}

std::vector<uint8_t> CellApp::handleCombatSkillCast(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());

    auto msg = protocol::MessageCodec::decodeBody<protocol::CombatSkillCast>(bodyData);

    // Handle skill logic (P2-1b: presence check = entity belongs to some Scene)
    const bool caster_present = find_scene_by_entity(msg.casterId) != nullptr;
    const bool target_present = find_scene_by_entity(msg.targetId) != nullptr;

    if (caster_present && target_present) {
        // Simplified damage calculation
        protocol::CombatDamage damageMsg;
        damageMsg.targetId = msg.targetId;
        damageMsg.damage = -10;  // fixed damage
        damageMsg.sourceId = msg.casterId;

        auto damageData = protocol::MessageCodec::encode(damageMsg);

        // Broadcast damage
        broadcastToViewers(msg.targetId, damageData);

        worldLog().info("Skill cast: " + std::to_string(msg.casterId) + " -> "
                    + std::to_string(msg.targetId) + " (skill: "
                    + std::to_string(msg.skillId) + ")");
    }

    return {};
}

void CellApp::broadcastToViewers(EntityID entity_id, const std::vector<uint8_t>& message) {
    // P1-3: viewer-set driven — the recipient set is the SceneAoi view query of the
    // Scene the entity lives in (AOI belongs to the scene, isolated by scene_id).
    // Delivery surface: for each viewer, re-encode the frame header with that viewer's
    // session id (body unchanged) over the 939 client_deliver gateway downlink; viewers
    // without a session (NPCs and other non-player entities) simply fall through.
    apollo::game::world::Scene* scene = find_scene_by_entity(entity_id);
    if (scene == nullptr) {
        return;
    }
    if (message.size() < sizeof(protocol::MessageHeader)) {
        return;  // do not broadcast a truncated frame
    }
    const auto header = protocol::MessageCodec::parseHeader(message);
    const std::vector<uint8_t> body(message.begin() + sizeof(protocol::MessageHeader),
                                    message.end());
    const auto viewers = scene->aoi().viewers_of(apollo::game::core::EntityId(entity_id));
    std::size_t delivered = 0;
    for (const auto& viewer : viewers) {
        const auto viewer_session = session_of_entity(viewer.value(), scene);
        if (viewer_session == 0) {
            continue;
        }
        protocol::MessageHeader routed = header;
        routed.sessionId = viewer_session;
        auto frame = protocol::MessageCodec::encodeHeader(routed);
        frame.insert(frame.end(), body.begin(), body.end());
        deliverToClient(viewer_session, frame);
        ++delivered;
    }
    if (delivered != 0) {
        worldLog().info("broadcast: entity=" + std::to_string(entity_id) + " scene="
                    + std::to_string(scene->scene_id()) + " viewers="
                    + std::to_string(viewers.size()) + " delivered="
                    + std::to_string(delivered) + " bytes="
                    + std::to_string(message.size()));
    }
}

std::uint64_t CellApp::session_of_entity(EntityID entity_id,
                                         apollo::game::world::Scene* scene) const {
    if (scene == nullptr) {
        return 0;
    }
    const auto entity = apollo::game::core::EntityId(entity_id);
    for (const auto& player_id : scene->avatars()) {
        const auto avatar = scene->get_avatar(player_id);
        if (avatar && avatar->entity_id() == entity) {
            if (worldSessionManager_) {
                if (const auto session = worldSessionManager_->find_by_player(player_id)) {
                    return session->session_id();
                }
            }
            return 0;
        }
    }
    return 0;
}

apollo::game::world::Scene* CellApp::find_scene_by_entity(EntityID entity_id) {
    // Player entity → reverse look-up by Avatar entity id; non-player entity → direct
    // lookup in the Scene entity collection (P0-2 strong typing + P2-1b collections
    // belong to the Scene; an entity id belongs to exactly one scene)
    const auto avatar_entity_id = apollo::game::core::EntityId(entity_id);
    for (apollo::game::world::Scene* scene : world_->scenes()) {
        if (scene == nullptr) {
            continue;
        }
        if (scene->get_entity(avatar_entity_id) != nullptr) {
            return scene;
        }
        for (const auto& player_id : scene->avatars()) {
            const auto avatar = scene->get_avatar(player_id);
            if (avatar && avatar->entity_id() == avatar_entity_id) {
                return scene;
            }
        }
    }
    return nullptr;
}

} // namespace world_app
