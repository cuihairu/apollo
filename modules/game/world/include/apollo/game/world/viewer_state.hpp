#pragma once

#include "apollo/game/core/entity.hpp"

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace apollo::game::world {

// ViewerState (P1-3, contract viewer set, per-viewer water level):
//   One "currently visible subject set" per observer; the diff baseline for
//   AOI event dispatch — add returning true = the subject newly entered the
//   view (ENTER), remove returning true = the subject left the view (LEAVE),
//   visible true and not newly entered = a position update (SYNC). The AOI
//   implementation only computes the within-radius set; the authoritative
//   ledger of "who sees what" lives here.
//
// Single-writer convention: owned by the scene thread (same lifetime as
// SceneAoi), no internal locking.
class ViewerState {
public:
    // Register an observer (starting with an empty view; re-registration
    // clears and resets)
    void reset(apollo::game::core::EntityId observer);

    // Unregister an observer (along with its view ledger)
    void drop(apollo::game::core::EntityId observer);

    // Whether the observer is registered
    [[nodiscard]] bool tracked(apollo::game::core::EntityId observer) const noexcept;

    // Whether subject is currently in observer's view (unregistered observer -> false)
    [[nodiscard]] bool visible(apollo::game::core::EntityId observer,
                               apollo::game::core::EntityId subject) const noexcept;

    // Snapshot of the subjects in observer's view
    [[nodiscard]] std::vector<apollo::game::core::EntityId> visible_set(
        apollo::game::core::EntityId observer) const;

    // Record subject into observer's view; returns true = previously not
    // visible (newly entered, ENTER)
    bool add(apollo::game::core::EntityId observer, apollo::game::core::EntityId subject);

    // Remove subject from observer's view; returns true = previously visible
    // (left the view, LEAVE)
    bool remove(apollo::game::core::EntityId observer, apollo::game::core::EntityId subject);

    // Remove subject from every observer's view; returns the affected
    // observers (LEAVE face)
    std::vector<apollo::game::core::EntityId> remove_everywhere(
        apollo::game::core::EntityId subject);

    // Number of registered observers (observable)
    [[nodiscard]] std::size_t size() const noexcept { return views_.size(); }

private:
    std::unordered_map<std::uint64_t, std::unordered_set<std::uint64_t>> views_;
};

} // namespace apollo::game::world
