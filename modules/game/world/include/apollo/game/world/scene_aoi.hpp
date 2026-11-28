#pragma once

#include "apollo/game/core/entity.hpp"
#include "apollo/game/world/viewer_state.hpp"

#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

namespace apollo::game::world {

// SceneAoi (established in P0-3; converged in P1-3 into the repo's single AOI
// implementation): Scene's interest-management member (contract §2.8: AOI
// belongs to scene, isolated by scene_id).
//
// Nine-grid AOI, decoupled from entity types (it knows only EntityId +
// position values) -- semantics ported from world_app::AOIManager (after
// P1-3 both the WorldApp side and the legacy aoi.cpp implementations were
// retired). Each Scene owns one SceneAoi instance, so isolation by scene
// comes for free.
//
// Event face (completed in P1-3; contract §13, the three events
// ENTER/SYNC/LEAVE):
//   - Enter: the subject enters an observer's view (fired once per direction
//     of the pair);
//   - Sync: the subject updates position while in view (including the initial
//     view seeding on entry);
//   - Leave: the subject leaves an observer's view (covering all observers
//     when the leave set is processed).
// The diff baseline is ViewerState (per-observer watermark); the sink defaults
// to silent and is injected by Scene/host (the gateway delivery face is left
// to P3-2).
class SceneAoi {
public:
    struct Vec3 {
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
    };

    // ---- Event face (single-process shape; cross-process delivery follows
    // the P3-2 gateway face) ----
    struct Event {
        enum class Kind : std::uint8_t { Enter = 0, Sync, Leave };
        Kind kind = Kind::Enter;
        apollo::game::core::EntityId observer{};  // who receives the event (observer)
        apollo::game::core::EntityId subject{};   // who it is about (subject)
    };
    using EventSink = std::function<void(const Event&)>;

    // Register the event sink (synchronous dispatch; silent by default)
    void set_event_sink(EventSink sink);

    // Degenerate default 1x1 grid (enter/move/leave work; queries degrade to
    // global radius filtering)
    SceneAoi()
        : SceneAoi(0.0f, 0.0f, 1.0f, 20.0f) {
    }
    SceneAoi(float width, float height, float grid_size, float view_radius);

    // ---- Set maintenance (maintenance is dispatch: the Enter/Sync/Leave
    // event face is documented in the class comment) ----
    void enter(apollo::game::core::EntityId id, const Vec3& position);
    void move(apollo::game::core::EntityId id, const Vec3& new_position);
    void leave(apollo::game::core::EntityId id);

    // ---- Queries ----
    // Entities in view (including self; grids needed to cover the view radius
    // + radius filtering)
    [[nodiscard]] std::vector<apollo::game::core::EntityId> viewers_of(
        apollo::game::core::EntityId id) const;
    [[nodiscard]] std::vector<apollo::game::core::EntityId> viewers_at(
        const Vec3& position) const;
    [[nodiscard]] bool contains(apollo::game::core::EntityId id) const noexcept;
    [[nodiscard]] std::size_t entity_count() const noexcept;

private:
    int grid_x(float x) const noexcept;
    int grid_y(float y) const noexcept;
    int grid_id(const Vec3& position) const noexcept;

    float width_ = 0.0f;
    float height_ = 0.0f;
    float grid_size_ = 1.0f;
    float view_radius_ = 20.0f;
    int grid_cols_ = 0;
    int grid_rows_ = 0;

    std::vector<std::vector<apollo::game::core::EntityId>> grids_;
    std::unordered_map<std::uint64_t, int> entity_grid_;
    std::unordered_map<std::uint64_t, Vec3> positions_;
    ViewerState viewer_state_;  // per-observer view watermark (event diff baseline)
    EventSink sink_;
};

} // namespace apollo::game::world
