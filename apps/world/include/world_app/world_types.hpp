#pragma once

#include <cmath>
#include <cstdint>

namespace world_app {

using EntityID = uint64_t;
using SpaceID = uint32_t;

// L108 ID domain split: a Cell is a spatial partition and the executor process is
// the hosting process — the two domains are not mixed. The current
// implementation still runs "one full-magnitude Cell per Space", so a single
// executor process can host multiple Cell partitions (one per Space);
// executor_id corresponds to CellRegistration::cell_id.
using CellPartitionId = uint64_t;
using CellExecutorId = uint64_t;

// Entity type
enum class EntityType : uint8_t {
    UNKNOWN = 0,
    PLAYER = 1,
    NPC = 2,
    MONSTER = 3,
    PET = 4,
};

// Position
struct Position {
    float x, y, z;
    Position() : x(0), y(0), z(0) {}
    Position(float x_, float y_, float z_) : x(x_), y(y_), z(z_) {}

    float distanceTo(const Position& other) const {
        float dx = x - other.x;
        float dy = y - other.y;
        float dz = z - other.z;
        return std::sqrt(dx*dx + dy*dy + dz*dz);
    }
};

// P2-1b: Entity/PlayerEntity/EntityManager have been removed from WorldApp —
// entity collections belong to Scene (scene.hpp:33 already ruled "take over
// EntityManager duties, behavior-equivalent migration"): player entities enter
// avatars_ via the attach path, non-player entities enter entities_ via
// spawn_entity. This header keeps only the enums and position type shared by
// the message surface.

} // namespace world_app
