#pragma once
//
// AttrSyncScheduler — priority and throttling scheduler (attribute-sync §5).
//
// Responsibilities:
//   - Per-viewer token bucket: bandwidth budget, reset each tick (§5.1)
//   - Entity priority: importance × 1000 + dirty_count (§5.2; distance/visible
//     awaits integration with the scene position surface and currently carries 0 weight)
//   - min_interval throttle tiers: INSTANT(0) / HIGH(1) / NORM(4) / LOW(20) (§5.3)
//   - Starvation protection: force a send once deferred >= max_defer_ticks (§5.2)
//
// Scheduling flow (schedule):
//   1. Filter: skip entities inside their min_interval window (starving ones excepted)
//   2. Sort: priority descending (importance first, dirty breaks ties, entity_id orders)
//   3. Greedy packing: collect per entity → emit while encoded size <= headroom, stop when headroom runs out
//
// Single writer: owned by the scene thread, no internal locking.
//

#include <cstdint>
#include <limits>
#include <unordered_map>
#include <vector>

#include "apollo/game/attrsync/delta_builder.hpp"

namespace apollo::game::attrsync {

class AttrSyncManager;

class AttrSyncScheduler {
public:
    explicit AttrSyncScheduler(AttrSyncManager& mgr);

    // ---- §5.1 bandwidth budget ----
    // Per-tick byte cap (sum of encode_frame output). Default 3276 (32KB/s @ 10Hz)
    void set_bandwidth_budget(std::uint64_t bytes_per_tick) {
        bytes_per_tick_ = bytes_per_tick;
    }

    // ---- §5.2 entity priority ----
    // importance 0-255 (contract field importance(class)); default 0
    void set_entity_importance(std::uint64_t entity_id, std::uint8_t importance) {
        importance_[entity_id] = importance;
    }

    // ---- §5.3 min_interval throttle ----
    // Number of ticks; 0 = INSTANT (no throttling). Default 0
    void set_min_interval(std::uint64_t entity_id, std::uint32_t min_interval) {
        min_interval_[entity_id] = min_interval;
    }

    // ---- §5.2 starvation protection ----
    // Force a send once deferred beyond this many ticks (even if min_interval is unsatisfied). Default 100
    void set_max_defer_ticks(std::uint64_t ticks) { max_defer_ticks_ = ticks; }

    // ---- Tick advance ----
    // Increment the current tick number + reset per-viewer budgets
    void advance_tick();

    // ---- Scheduling ----
    // Given a viewer and its visible entity set, return the frames to deliver this tick
    // (priority-sorted, total encoded size <= budget). Updates last_sent_tick after sending.
    [[nodiscard]] std::vector<AttrSyncFrame> schedule(
        std::uint64_t viewer, const std::vector<std::uint64_t>& visible);

    // ---- Queries ----
    [[nodiscard]] std::uint64_t current_tick() const noexcept { return current_tick_; }
    [[nodiscard]] std::uint64_t budget_remaining(std::uint64_t viewer) const;

private:
    // Flattened (viewer, entity) key (same shape as AttrSyncManager::pair_key)
    static std::uint64_t pair_key(std::uint64_t viewer, std::uint64_t entity_id) {
        return (viewer << 32) | (entity_id & 0xFFFFFFFFull);
    }

    // Priority: importance is the primary weight, dirty_count breaks ties
    static std::uint64_t priority(std::uint64_t importance, std::uint64_t dirty) {
        return importance * 1000 + dirty;
    }

    AttrSyncManager& mgr_;

    // Per-viewer budget headroom
    std::unordered_map<std::uint64_t, std::uint64_t> budget_;
    // (viewer, entity) → last_sent_tick (MAX = never sent)
    std::unordered_map<std::uint64_t, std::uint64_t> last_sent_tick_;

    std::unordered_map<std::uint64_t, std::uint8_t> importance_;
    std::unordered_map<std::uint64_t, std::uint32_t> min_interval_;

    std::uint64_t bytes_per_tick_ = 3276;
    std::uint64_t max_defer_ticks_ = 100;
    std::uint64_t current_tick_ = 0;
};

}  // namespace apollo::game::attrsync
