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

std::uint64_t CellApp::resolve_scene_id(std::uint64_t space_id) const {
    // One process, one scene per entry (P1-1 contract); unknown spaces fall back to the
    // default scene - equivalent to the old space-agnostic "everything in the global table"
    // behavior of create.
    const auto route = spaceToScene_.find(space_id);
    return route != spaceToScene_.end() ? route->second : defaultSceneId_;
}

std::uint64_t CellApp::space_of_player(std::uint64_t player_id) const {
    // The scene an avatar is attached to is the only authority (the session space field in
    // scene_transfer is just a routing projection and is not reverse-derived here): scan scenes
    // for has_avatar, then reverse-lookup the space via spaceToScene_ (the default Space has no
    // registered route -> 0, consistent with the "unregistered = fall back to default" contract).
    apollo::game::core::PlayerId pid{player_id};
    apollo::game::world::Scene* holder = nullptr;
    for (apollo::game::world::Scene* scene : world_->scenes()) {
        if (scene != nullptr && scene->has_avatar(pid)) {
            holder = scene;
            break;
        }
    }
    if (holder == nullptr) {
        return 0;
    }
    const auto holder_scene = holder->scene_id();
    for (const auto& [space_id, target_scene] : spaceToScene_) {
        if (target_scene == holder_scene) {
            return space_id;
        }
    }
    return 0;  // default Space (no registered route)
}

apollo::game::world::SceneDescriptor space_descriptor_for(const WorldAppConfig& config,
                                                          std::uint64_t space_id,
                                                          const std::string& name) {
    // Shared wiring for both the declaration (--add-space) and assignment (962) faces; geometry = global fields.
    apollo::game::world::SceneDescriptor descriptor;
    descriptor.map_id = 1;  // the only registered map asset - the static asset face never invents ids
    descriptor.map_name = name.empty() ? ("space-" + std::to_string(space_id)) : name;
    descriptor.width = config.spaceWidth;
    descriptor.height = config.spaceHeight;
    descriptor.grid_size = config.gridSize;
    descriptor.view_radius = config.viewRadius;
    return descriptor;
}

const std::string& declared_space_name(const WorldAppConfig& config,
                                       std::uint64_t space_id) {
    // Declared-name lookup (L100 multi-Space declaration face, wired in a later batch): a
    // declared space_id returns its declared name; undeclared/default Space returns empty and
    // the caller uses space_descriptor_for's space-<id> fallback.
    static const std::string kEmpty;
    for (const auto& decl : config.spaces) {
        if (decl.space_id == space_id) {
            return decl.name;
        }
    }
    return kEmpty;
}

std::uint64_t CellApp::add_space(std::uint64_t space_id,
                                 const apollo::game::world::SceneDescriptor& descriptor) {
    // L99: explicit registration face - space_id (route-key domain) and scene_id (world
    // auto-increment domain) are numerically independent. This method only creates the scene
    // and registers the route, no Instance (a persistent open Space can exist without a
    // temporary Instance; the gameplay side creates one via the instance admission face).
    const auto existing = spaceToScene_.find(space_id);
    if (existing != spaceToScene_.end()) {
        return existing->second;  // idempotent: repeated registration does not rebuild the scene
    }
    auto* scene = world_->create_scene(descriptor);
    if (scene == nullptr) {
        return 0;  // invalid descriptor (rejected by is_valid)
    }
    spaceToScene_[space_id] = scene->scene_id();
    return scene->scene_id();
}

std::uint64_t CellApp::remove_space(std::uint64_t space_id) {
    // L108 first slice: revoke face - World notifies this cell via 962 ready=0 to yield a Space.
    // Returns the revoked scene id (0 = not revoked): the default Space is the process skeleton
    // and does not participate in reclamation; unknown spaces are idempotent; occupied spaces
    // (avatar_count > 0) are refused with the route kept - no entity migration/destruction;
    // rebalance/drain coupling comes in later batches. If empty, erase the route first, then
    // destroy the scene (World::destroy_scene itself refuses scenes with live Instances; the
    // ordering prevents use-after-free, caught in practice on the sanitizer tree).
    // Kernel-thread context (same as add_space): the route table and world containers are
    // single-written by the game thread.
    if (space_id == defaultSpaceId_) {
        return 0;  // default Space is never reclaimed
    }
    const auto route = spaceToScene_.find(space_id);
    if (route == spaceToScene_.end()) {
        return 0;  // idempotent: no route to revoke
    }
    const std::uint64_t scene_id = route->second;
    const auto* scene = world_->find_scene(scene_id);
    if (scene == nullptr) {
        spaceToScene_.erase(route);  // stale route: clearing the table is enough
        return 0;
    }
    if (scene->avatar_count() != 0) {
        return 0;  // occupied: refused, route kept
    }
    spaceToScene_.erase(route);
    if (world_->destroy_scene(scene_id)) {
        return scene_id;
    }
    spaceToScene_[space_id] = scene_id;  // restore the route on destroy failure, keeping both alive
    return 0;
}

bool CellApp::request_space_revoke(std::uint64_t space_id) {
    // Admission point (L108 occupancy-coupling slice): enqueue only, never read kernel state
    // (cross-thread safety face follows the submitIntent discipline - world state may be read
    // or written only on the kernel thread); the default Space is refused (same contract as
    // remove_space) and duplicate pending revocations are refused idempotently.
    if (space_id == defaultSpaceId_) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(pendingRevokesMutex_);
        if (!pendingRevokesSet_.insert(space_id).second) {
            return false;  // already in the pending-revoke table
        }
    }
    pendingRevokes_.fetch_add(1, std::memory_order_acq_rel);
    return true;
}

void CellApp::cancel_space_revoke(std::uint64_t space_id) {
    {
        std::lock_guard<std::mutex> lock(pendingRevokesMutex_);
        if (pendingRevokesSet_.erase(space_id) == 0) {
            return;
        }
    }
    pendingRevokes_.fetch_sub(1, std::memory_order_acq_rel);
}

void CellApp::drainPendingRevokes() {
    // Retry at tick boundaries (L108 occupancy-coupling slice, kernel-thread single writer):
    // a vacated space revokes successfully and leaves the table; an occupied one is refused
    // and stays for the next tick; a vanished route (revoked by another face) leaves directly.
    if (pendingRevokes_.load(std::memory_order_acquire) == 0) {
        return;
    }
    std::size_t done = 0;
    {
        std::lock_guard<std::mutex> lock(pendingRevokesMutex_);
        for (auto it = pendingRevokesSet_.begin(); it != pendingRevokesSet_.end();) {
            const auto space_id = *it;
            if (spaceToScene_.find(space_id) == spaceToScene_.end()) {
                it = pendingRevokesSet_.erase(it);  // route vanished: remove from the table
                ++done;
                continue;
            }
            if (remove_space(space_id) != 0) {
                it = pendingRevokesSet_.erase(it);
                ++done;
                worldLog().info("space revoked (pending retry): space="
                                + std::to_string(space_id));
                // Remote destroy acknowledgement (L134 two-cell reclaim confirmation batch):
                // enqueue only when remove_space truly destroyed the scene (not an occupancy
                // refusal or vanished route) - the host reports back to World via 969, which
                // confirms the remote reclaim on this basis (D14 #4).
                {
                    std::lock_guard<std::mutex> lock(completedReclaimsMutex_);
                    completedReclaims_.push_back(space_id);
                }
                continue;
            }
            ++it;  // occupied: retry next tick
        }
    }
    if (done != 0) {
        pendingRevokes_.fetch_sub(done, std::memory_order_acq_rel);
    }
}

std::vector<std::uint64_t> CellApp::takeCompletedReclaims() {
    // Dequeue remote destroy acknowledgements (L134 two-cell reclaim confirmation batch):
    // taken at the host tick boundary (kernel-thread context), then each is sent via the
    // registered connection as 969 - World accounting is the confirmation face.
    std::vector<std::uint64_t> out;
    {
        std::lock_guard<std::mutex> lock(completedReclaimsMutex_);
        out.swap(completedReclaims_);
    }
    return out;
}

std::size_t CellApp::completed_reclaim_count() const {
    std::lock_guard<std::mutex> lock(completedReclaimsMutex_);
    return completedReclaims_.size();
}

void CellApp::ensureDefaultScene() {
    // P0-3: world.create_scene path (replacing the old three-layer ensureDefaultMapInstance
    // shell). Minimal closed loop: 1 scene (descriptor bound to a map asset) + 1 instance
    // (advanced through the eight states to Running).
    if (world_->find_scene(defaultSceneId_) != nullptr) {
        return;
    }

    apollo::game::world::SceneDescriptor descriptor;
    descriptor.map_id = 1;
    descriptor.map_name =
        config_.spaceName.empty() ? std::string("default-world") : config_.spaceName;
    descriptor.width = config_.spaceWidth;
    descriptor.height = config_.spaceHeight;
    descriptor.grid_size = config_.gridSize;
    descriptor.view_radius = config_.viewRadius;

    auto* scene = world_->create_scene(descriptor);
    if (scene == nullptr) {
        throw std::runtime_error("failed to create default scene (invalid descriptor)");
    }
    defaultSceneId_ = scene->scene_id();

    defaultInstance_ = world_->create_instance(defaultSceneId_, "default");
    // Advance through the eight states to Running (Create->Initialize->Waiting->Running; each state validated)
    defaultInstance_->initialize();
    defaultInstance_->ready();
    defaultInstance_->start();

    // space -> scene route registration (P1-1 scene-switch target resolution; more scenes come with more descriptors)
    spaceToScene_[defaultSpaceId_] = defaultSceneId_;
}

} // namespace world_app
