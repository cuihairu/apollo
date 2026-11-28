#include "apollo/game/world/scene_aoi.hpp"

#include <algorithm>
#include <cmath>

namespace apollo::game::world {

namespace {
float distance_squared(const SceneAoi::Vec3& a, const SceneAoi::Vec3& b) {
    const float dx = a.x - b.x;
    const float dy = a.y - b.y;
    const float dz = a.z - b.z;
    return dx * dx + dy * dy + dz * dz;
}
} // namespace

SceneAoi::SceneAoi(float width, float height, float grid_size, float view_radius)
    : width_(width)
    , height_(height)
    , grid_size_(grid_size > 0.0f ? grid_size : 1.0f)
    , view_radius_(view_radius) {
    grid_cols_ = static_cast<int>(std::ceil(width_ / grid_size_));
    grid_rows_ = static_cast<int>(std::ceil(height_ / grid_size_));
    if (grid_cols_ <= 0) {
        grid_cols_ = 1;
    }
    if (grid_rows_ <= 0) {
        grid_rows_ = 1;
    }
    grids_.resize(static_cast<std::size_t>(grid_cols_) * static_cast<std::size_t>(grid_rows_));
}

void SceneAoi::set_event_sink(EventSink sink) {
    sink_ = std::move(sink);
}

void SceneAoi::enter(apollo::game::core::EntityId id, const Vec3& position) {
    if (!id.is_valid() || entity_grid_.count(id.value()) != 0) {
        return;
    }
    const int gid = grid_id(position);
    grids_[static_cast<std::size_t>(gid)].push_back(id);
    entity_grid_[id.value()] = gid;
    positions_[id.value()] = position;

    // Event dispatch (three faces: Enter/Sync/Leave, see class comment): lay
    // the initial view floor for id — every existing entity within the radius
    // gets a Sync delivered to id; symmetrically, each existing entity
    // receives an Enter for id. Book the water level before dispatching (so
    // the visible observation face stays consistent with the event order).
    viewer_state_.reset(id);
    for (const auto other : viewers_at(position)) {
        if (other == id) {
            continue;
        }
        viewer_state_.add(id, other);
        viewer_state_.add(other, id);
        if (sink_) {
            sink_(Event{Event::Kind::Sync, id, other});
            sink_(Event{Event::Kind::Enter, other, id});
        }
    }
}

void SceneAoi::move(apollo::game::core::EntityId id, const Vec3& new_position) {
    auto it = entity_grid_.find(id.value());
    if (it == entity_grid_.end()) {
        return;
    }
    const int new_gid = grid_id(new_position);
    if (new_gid != it->second) {
        auto& old_grid = grids_[static_cast<std::size_t>(it->second)];
        old_grid.erase(std::remove(old_grid.begin(), old_grid.end(), id), old_grid.end());
        grids_[static_cast<std::size_t>(new_gid)].push_back(id);
        it->second = new_gid;
    }
    positions_[id.value()] = new_position;

    if (!viewer_state_.tracked(id)) {
        return;  // no water level (entry never registered via enter) — grid maintenance only
    }

    // Diff dispatch (radius symmetry: o is in id's new neighbor set iff id is
    // in o's new neighbor set)
    std::vector<apollo::game::core::EntityId> others;
    for (const auto other : viewers_at(new_position)) {
        if (other != id) {
            others.push_back(other);
        }
    }

    // observer=id face: left view -> Leave, newly entered -> Enter,
    // still in view -> Sync
    const auto before = viewer_state_.visible_set(id);
    for (const auto subject : before) {
        if (std::find(others.begin(), others.end(), subject) == others.end()) {
            viewer_state_.remove(id, subject);
            if (sink_) {
                sink_(Event{Event::Kind::Leave, id, subject});
            }
        }
    }
    for (const auto subject : others) {
        if (!viewer_state_.visible(id, subject)) {
            viewer_state_.add(id, subject);
            if (sink_) {
                sink_(Event{Event::Kind::Enter, id, subject});
            }
        } else if (sink_) {
            sink_(Event{Event::Kind::Sync, id, subject});
        }
    }

    // observer=other face (symmetric): affected observers = new neighbors
    // union old view (those in the old view but not in the new neighbor set:
    // id has left their radius -> Leave)
    std::vector<apollo::game::core::EntityId> affected = others;
    for (const auto subject : before) {
        if (std::find(affected.begin(), affected.end(), subject) == affected.end()) {
            affected.push_back(subject);
        }
    }
    for (const auto observer : affected) {
        const bool sees_id =
            std::find(others.begin(), others.end(), observer) != others.end();
        if (sees_id) {
            if (viewer_state_.add(observer, id)) {
                if (sink_) {
                    sink_(Event{Event::Kind::Enter, observer, id});
                }
            } else if (sink_) {
                sink_(Event{Event::Kind::Sync, observer, id});
            }
        } else if (viewer_state_.remove(observer, id)) {
            if (sink_) {
                sink_(Event{Event::Kind::Leave, observer, id});
            }
        }
    }
}

void SceneAoi::leave(apollo::game::core::EntityId id) {
    auto it = entity_grid_.find(id.value());
    if (it == entity_grid_.end()) {
        return;
    }
    auto& grid = grids_[static_cast<std::size_t>(it->second)];
    grid.erase(std::remove(grid.begin(), grid.end(), id), grid.end());
    entity_grid_.erase(it);
    positions_.erase(id.value());

    // Event dispatch: subjects within id's view receive a Leave for id
    // (observer side), then id's own view is unregistered; afterwards sweep
    // the global water level to remove id from every observer's view (each
    // of them receives a Leave).
    if (sink_) {
        for (const auto subject : viewer_state_.visible_set(id)) {
            sink_(Event{Event::Kind::Leave, id, subject});
        }
    }
    viewer_state_.drop(id);
    if (sink_) {
        for (const auto observer : viewer_state_.remove_everywhere(id)) {
            sink_(Event{Event::Kind::Leave, observer, id});
        }
    } else {
        (void)viewer_state_.remove_everywhere(id);
    }
}

std::vector<apollo::game::core::EntityId> SceneAoi::viewers_of(
    apollo::game::core::EntityId id) const {
    auto pos_it = positions_.find(id.value());
    if (pos_it == positions_.end()) {
        return {};
    }
    auto result = viewers_at(pos_it->second);
    // viewers_at includes the entity itself; "entities in view" semantics
    // keep it (callers may filter it out themselves)
    return result;
}

std::vector<apollo::game::core::EntityId> SceneAoi::viewers_at(const Vec3& position) const {
    std::vector<apollo::game::core::EntityId> result;
    const int cx = grid_x(position.x);
    const int cy = grid_y(position.y);
    const float radius_sq = view_radius_ * view_radius_;

    // Search every grid that can intersect the configured radius. A fixed
    // 3x3 neighborhood loses visible entities when radius > grid_size.
    const int grid_range = static_cast<int>(std::ceil(view_radius_ / grid_size_));
    const int min_x = std::max(0, cx - grid_range);
    const int max_x = std::min(grid_cols_ - 1, cx + grid_range);
    const int min_y = std::max(0, cy - grid_range);
    const int max_y = std::min(grid_rows_ - 1, cy + grid_range);
    for (int gy = min_y; gy <= max_y; ++gy) {
        for (int gx = min_x; gx <= max_x; ++gx) {
            for (const auto& id : grids_[static_cast<std::size_t>(gy) *
                                         static_cast<std::size_t>(grid_cols_) +
                                         static_cast<std::size_t>(gx)]) {
                const auto pos_it = positions_.find(id.value());
                if (pos_it != positions_.end() &&
                    distance_squared(pos_it->second, position) <= radius_sq) {
                    result.push_back(id);
                }
            }
        }
    }
    return result;
}

bool SceneAoi::contains(apollo::game::core::EntityId id) const noexcept {
    return entity_grid_.count(id.value()) != 0;
}

std::size_t SceneAoi::entity_count() const noexcept {
    return entity_grid_.size();
}

int SceneAoi::grid_x(float x) const noexcept {
    int gx = static_cast<int>(std::floor(x / grid_size_));
    gx = std::max(0, std::min(gx, grid_cols_ - 1));
    return gx;
}

int SceneAoi::grid_y(float y) const noexcept {
    int gy = static_cast<int>(std::floor(y / grid_size_));
    gy = std::max(0, std::min(gy, grid_rows_ - 1));
    return gy;
}

int SceneAoi::grid_id(const Vec3& position) const noexcept {
    return grid_y(position.y) * grid_cols_ + grid_x(position.x);
}

} // namespace apollo::game::world
