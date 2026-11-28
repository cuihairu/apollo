#include "apollo/game/attrsync/attr_sync_scheduler.hpp"

#include <algorithm>

#include "apollo/game/attrsync/attr_sync_manager.hpp"
#include "apollo/game/attrsync/frame_codec.hpp"

namespace apollo::game::attrsync {

AttrSyncScheduler::AttrSyncScheduler(AttrSyncManager& mgr) : mgr_(mgr) {}

void AttrSyncScheduler::advance_tick() {
    ++current_tick_;
    // Reset the budget every tick (§5.1: each broadcast tick draws bytes from the budget)
    for (auto& [viewer, remaining] : budget_) {
        remaining = bytes_per_tick_;
    }
}

std::vector<AttrSyncFrame> AttrSyncScheduler::schedule(
    std::uint64_t viewer, const std::vector<std::uint64_t>& visible) {
    std::vector<AttrSyncFrame> out;

    // Budget headroom (initialized to the full amount the first time this viewer is scheduled)
    auto budget_it = budget_.find(viewer);
    if (budget_it == budget_.end()) {
        budget_it = budget_.emplace(viewer, bytes_per_tick_).first;
    }
    std::uint64_t remaining = budget_it->second;

    // 1. Filter + gather candidates (with priority signals)
    struct Candidate {
        std::uint64_t entity_id;
        std::uint64_t prio;
        bool starving;
    };
    std::vector<Candidate> candidates;
    candidates.reserve(visible.size());

    for (const auto entity_id : visible) {
        const auto key = pair_key(viewer, entity_id);
        const auto last_it = last_sent_tick_.find(key);
        const bool never_sent = last_it == last_sent_tick_.end();
        const std::uint64_t last =
            never_sent ? std::numeric_limits<std::uint64_t>::max() : last_it->second;

        // Starvation check: number of deferred ticks (never-sent counts as 0 and does not trigger starvation)
        const std::uint64_t deferred =
            never_sent ? 0
                       : (current_tick_ >= last ? current_tick_ - last : 0);
        const bool starving = deferred >= max_defer_ticks_;

        // min_interval window (§5.3): INSTANT(0) is not throttled; never-sent passes through
        const auto itv_it = min_interval_.find(entity_id);
        const std::uint32_t min_itv =
            itv_it != min_interval_.end() ? itv_it->second : 0;
        const bool interval_ok =
            never_sent || min_itv == 0 ||
            (current_tick_ >= last && current_tick_ - last >= min_itv);

        if (!interval_ok && !starving) {
            continue;  // inside the throttle window and not starving → defer
        }

        // Priority signals: importance + dirty_count (§5.2)
        const auto imp_it = importance_.find(entity_id);
        const std::uint64_t importance =
            imp_it != importance_.end() ? imp_it->second : 0;
        std::uint64_t dirty = 0;
        if (mgr_.has_entity(entity_id)) {
            dirty = mgr_.entity_attrs(entity_id).dirty_count();
        }
        candidates.push_back(
            {entity_id, priority(importance, dirty), starving});
    }

    // 2. Sort: priority descending, entity_id ascending as tiebreaker
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate& a, const Candidate& b) {
                  if (a.prio != b.prio) {
                      return a.prio > b.prio;
                  }
                  return a.entity_id < b.entity_id;
              });

    // 3. Greedy packing
    for (const auto& cand : candidates) {
        if (remaining == 0) {
            break;
        }
        // Read-only pre-check (does not advance acked, avoiding loss of data in deferred frames)
        auto peeked = mgr_.peek(viewer, cand.entity_id);
        if (peeked.empty() || (peeked.size() == 1 &&
                               peeked[0].deltas.empty() && !peeked[0].is_snapshot)) {
            continue;  // no changes or empty delta
        }
        // Encoded-size check (§5.1: budget exhausted → keep in queue, never drop truth)
        std::uint64_t encoded = 0;
        for (const auto& f : peeked) {
            encoded += encode_frame(f).size();
        }
        if (encoded > remaining) {
            continue;  // over budget → defer to next tick
        }
        // Final collection (advances acked + clears dirty)
        auto frames = mgr_.collect(viewer, cand.entity_id);
        remaining -= encoded;
        last_sent_tick_[pair_key(viewer, cand.entity_id)] = current_tick_;
        out.insert(out.end(), std::make_move_iterator(frames.begin()),
                   std::make_move_iterator(frames.end()));
    }

    budget_it->second = remaining;
    return out;
}

std::uint64_t AttrSyncScheduler::budget_remaining(std::uint64_t viewer) const {
    auto it = budget_.find(viewer);
    return it != budget_.end() ? it->second : bytes_per_tick_;
}

}  // namespace apollo::game::attrsync
