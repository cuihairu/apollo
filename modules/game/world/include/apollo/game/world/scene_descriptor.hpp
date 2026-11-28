#pragma once

#include <cstdint>
#include <string>

namespace apollo::game::world {

// SceneDescriptor (a P0-3 layering artifact): a Map asset reference
// (term-contract section 1.1 "map asset" — a reference to the offline-baked
// terrain/collision/pathfinding asset), kept separate from the runtime Scene.
//
// After tearing down the three-layer shell (MapInstance -> WorldSpace ->
// Scene):
//   map asset (Descriptor, static declaration) --create_scene--> Scene
//   (runtime container)
// Descriptor is a value type: it carries no runtime state and takes no part
// in ticks.
struct SceneDescriptor {
    std::uint64_t map_id = 0;      // map asset id (offline-baked asset reference; 0 = no asset bound)
    std::string map_name;          // map asset name (e.g. "default-world")
    float width = 0.0f;            // map dimensions (input to AOI grid partitioning)
    float height = 0.0f;
    float grid_size = 1.0f;        // AOI grid cell edge length
    float view_radius = 20.0f;     // AOI view radius

    [[nodiscard]] bool is_valid() const noexcept {
        return map_id != 0 && !map_name.empty();
    }
};

} // namespace apollo::game::world