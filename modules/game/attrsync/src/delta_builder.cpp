#include "apollo/game/attrsync/delta_builder.hpp"

#include <algorithm>
#include <map>
#include <unordered_map>

namespace apollo::game::attrsync {

AttrSyncFrame DeltaBuilder::build(std::uint64_t entity_id,
                                   std::uint64_t viewer_id,
                                   const EntityAttrs& attrs,
                                   const ViewerAttrState& viewer) const {
    AttrSyncFrame frame;
    frame.entity_id = entity_id;

    const auto& history = attrs.history();
    auto world_seq = history.world_seq();
    auto acked = viewer.acked_seq(entity_id);
    frame.base_seq = acked;

    // ── snapshot switchover conditions (§3.3) ──
    // 1. Entity has no changes
    if (world_seq == 0) {
        frame.is_snapshot = false;
        return frame;
    }

    // 2. First time entering view (acked_seq == 0 and world_seq > 0)
    if (acked == 0) {
        frame.is_snapshot = true;
        fill_snapshot(frame, viewer_id, entity_id, attrs);
        return frame;
    }

    // 3. History can no longer cover the peer's progress (world_seq - acked > capacity)
    if (world_seq - acked > history.capacity()) {
        frame.is_snapshot = true;
        fill_snapshot(frame, viewer_id, entity_id, attrs);
        return frame;
    }

    // ── compute delta ──
    auto entries = history.entries_since(acked);

    // last-write-wins: keep only the last entry per attr_id
    std::unordered_map<std::uint32_t, std::int64_t> last_values;
    std::unordered_map<std::uint32_t, std::uint32_t> change_counts;
    for (const auto& entry : entries) {
        last_values[entry.attr_id] = entry.value;
        change_counts[entry.attr_id]++;
    }

    // Domain projection (§2.2): drop attrs invisible to this viewer (threshold counts post-prune entries)
    for (auto it = last_values.begin(); it != last_values.end();) {
        if (!visible(viewer_id, entity_id, it->first, attrs)) {
            it = last_values.erase(it);
        } else {
            ++it;
        }
    }

    // slice ordering exception (§3.4): a container shrink is final — entries for dead
    // slots overrun by the new length within the same batch are dropped (otherwise the
    // client would receive the length first and then writes to overrun slots). Ascending
    // composite-id output naturally puts "length (= base) before slot", so grow-direction
    // batches need no reordering at all.
    for (auto it = last_values.begin(); it != last_values.end();) {
        const auto coord = attrs.slice_coord(it->first);
        if (!coord || coord->slot == EntityAttrs::kSliceLenSlot) {
            ++it;
            continue;
        }
        const auto len_it = last_values.find(
            EntityAttrs::slice_slot_id(coord->base, EntityAttrs::kSliceLenSlot));
        const auto live_len = (len_it != last_values.end())
            ? static_cast<std::uint16_t>(len_it->second)
            : attrs.slice_len(coord->base);
        if (coord->slot > live_len) {
            it = last_values.erase(it);
        } else {
            ++it;
        }
    }

    // 4. Delta attr count exceeds threshold → go straight to snapshot
    if (last_values.size() > delta_attr_threshold_) {
        frame.is_snapshot = true;
        fill_snapshot(frame, viewer_id, entity_id, attrs);
        return frame;
    }

    // Assemble delta entries (attr_id ascending, deterministic output)
    frame.deltas.reserve(last_values.size());
    std::map<std::uint32_t, std::int64_t> ordered(last_values.begin(), last_values.end());
    for (const auto& [attr_id, value] : ordered) {
        AttrDelta delta;
        delta.attr_id = attr_id;
        delta.value = value;
        delta.change_n = change_counts[attr_id];
        frame.deltas.push_back(delta);
    }

    frame.is_snapshot = false;
    return frame;
}

void DeltaBuilder::fill_snapshot(AttrSyncFrame& frame, std::uint64_t viewer_id,
                                 std::uint64_t entity_id, const EntityAttrs& attrs) const {
    // Snapshot payload = full current values (§3.3; after domain pruning, domain projection §2.2)
    // base_seq = world_seq: a snapshot pushes the peer's progress straight to current
    frame.base_seq = attrs.history().world_seq();
    frame.deltas.clear();
    frame.deltas.reserve(attrs.values().size());
    // std::map iterates attr_id ascending (deterministic output)
    std::map<std::uint32_t, std::int64_t> ordered(attrs.values().begin(), attrs.values().end());
    for (const auto& [attr_id, value] : ordered) {
        if (!visible(viewer_id, entity_id, attr_id, attrs)) {
            continue;  // domain pruning: invisible to this observer
        }
        AttrDelta delta;
        delta.attr_id = attr_id;
        delta.value = value;
        delta.change_n = 1;  // snapshot entries carry no merge semantics
        frame.deltas.push_back(delta);
    }
}

bool DeltaBuilder::visible(std::uint64_t viewer_id, std::uint64_t entity_id,
                           std::uint32_t attr_id, const EntityAttrs& attrs) const {
    switch (attrs.domain(attr_id)) {
    case AttrDomain::kSelf:
        // Visible to the owner only (§2.2 SELF: CASH, quest progress)
        return viewer_id == entity_id;
    case AttrDomain::kTeam:
    case AttrDomain::kGuild:
        // Team/guild domains go through the group gate (unset = invisible; membership data lives with the host)
        return group_gate_ != nullptr && group_gate_(viewer_id, entity_id, attrs.domain(attr_id));
    case AttrDomain::kPublic:
    case AttrDomain::kWorld:
    default:
        return true;
    }
}

}  // namespace apollo::game::attrsync
