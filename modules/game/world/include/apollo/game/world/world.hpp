#pragma once

#include "apollo/game/core/entity.hpp"
#include "apollo/game/cell/avatar.hpp"
#include "apollo/game/world/instance.hpp"
#include "apollo/game/world/scene.hpp"
#include "apollo/game/world/scene_descriptor.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace apollo::game::world {

// World: the in-process runtime container of the game logic process, managing
// multiple Scenes and Instances.
//
// Landing spot for the target APIs of task brief section 27 (real code paths
// from P0-3 onward):
//   world.create_scene(descriptor)          -> build a runtime Scene (+ AOI grid)
//   scene.create_instance(...)              -> Instance (carrier of the
//                                               gameplay eight states, see instance.hpp)
//   instance.enter(player_id) / leave(...)  -> player enter/leave
//
// World does no persistence (world configuration belongs to the Definition
// layer); its lifetime follows the World process start/stop.
class World {
public:
    // Create a runtime scene: returns nullptr on descriptor validation failure
    // (no asset bound). scene_ids are assigned by increment (monotonic within
    // the process; 0 is reserved as an invalid sentinel).
    Scene* create_scene(const SceneDescriptor& descriptor);
    Scene* find_scene(std::uint64_t scene_id);
    // Refuse to delete a Scene that still has an active Instance.
    bool destroy_scene(std::uint64_t scene_id);
    [[nodiscard]] std::size_t scene_count() const noexcept;
    [[nodiscard]] const std::vector<Scene*>& scenes() const noexcept;

    // Create a gameplay instance inside a scene (host-side entry point for
    // the scene.create_instance semantics: verify the scene exists + the
    // instance id is unique within the process)
    InstancePtr create_instance(std::uint64_t scene_id, const std::string& name = {});
    Instance* find_instance(Instance::InstanceId instance_id);
    // Scene -> instance lookup (for scene-change admission pre-checks; at
    // most one instance per scene — P1 contract)
    Instance* find_instance_by_scene(std::uint64_t scene_id);
    // Reclaim only terminal Instances; their temporary Scenes are released at
    // the same time. Repeated reclamation returns false.
    bool destroy_instance(Instance::InstanceId instance_id);
    [[nodiscard]] std::size_t instance_count() const noexcept;

    // Whole-world tick (called on the WorldHost service side; six phases per
    // scene)
    void tick(double delta_seconds) noexcept;

private:
    std::uint64_t next_scene_id_ = 1;
    Instance::InstanceId next_instance_id_ = 1;
    std::unordered_map<std::uint64_t, std::unique_ptr<Scene>> scenes_;
    std::vector<Scene*> scene_order_;  // creation order is observable
    std::unordered_map<Instance::InstanceId, InstancePtr> instances_;
};

} // namespace apollo::game::world
