#pragma once
//
// DeltaBuilder — per-viewer delta assembly (attribute-sync §3.2/§3.3).
//
// Input: EntityAttrs (attribute storage + ChangeHistory) + ViewerAttrState (viewer watermark)
// Output: AttrSyncFrame (a delta batch or a snapshot; for snapshots deltas already holds full current values)
//
// Snapshot switchover conditions (§3.3):
//   - world_seq == 0 (entity has no changes)
//   - world_seq - acked_seq > history capacity (history can no longer cover the peer's progress)
//   - delta attr count > threshold (a direct snapshot is cheaper)
//   - first time entering view (acked_seq == 0 and world_seq > 0)
//
// Domain projection (§2.2): both snapshots and deltas are pruned by the viewer's visible domain —
//   kPublic/kWorld always visible; kSelf only the owner (viewer_id == entity_id);
//   kTeam/kGuild decided by the group gate (unset = invisible).
//

#include <cstdint>
#include <functional>
#include <vector>

#include "apollo/game/attrsync/attr_delta.hpp"
#include "apollo/game/attrsync/attr_domain.hpp"
#include "apollo/game/attrsync/change_history.hpp"
#include "apollo/game/attrsync/entity_attrs.hpp"
#include "apollo/game/attrsync/viewer_attr_state.hpp"

namespace apollo::game::attrsync {

struct AttrSyncFrame {
    std::uint64_t entity_id = 0;
    std::uint64_t base_seq = 0;       // batch start point (history seq)
    std::vector<AttrDelta> deltas;     // delta entries; holds full current values for snapshots
    bool is_snapshot = false;          // true = snapshot mode (deltas already filled with full values)
    std::uint32_t epoch = 0;           // authoritative epoch (reserved for P3)
};

class DeltaBuilder {
public:
    // Team/guild domain membership check (host-injected: same_team / same_guild)
    using GroupGate = std::function<bool(std::uint64_t viewer,
                                         std::uint64_t entity,
                                         AttrDomain domain)>;

    // Build a delta frame. The viewer watermark is preset by the caller via set_acked.
    // Snapshot path: deltas filled with full current values; both paths go through domain pruning (§2.2).
    [[nodiscard]] AttrSyncFrame build(std::uint64_t entity_id,
                                      std::uint64_t viewer_id,
                                      const EntityAttrs& attrs,
                                      const ViewerAttrState& viewer) const;

    // Delta attr count threshold (go straight to snapshot once exceeded)
    void set_delta_attr_threshold(std::uint32_t threshold) {
        delta_attr_threshold_ = threshold;
    }

    // kTeam/kGuild visibility check (unset = those two domains are invisible)
    void set_group_gate(GroupGate gate) { group_gate_ = std::move(gate); }

private:
    // Snapshot payload assembly: deltas filled with full current values (after domain pruning), base_seq pushed to world_seq
    void fill_snapshot(AttrSyncFrame& frame, std::uint64_t viewer_id,
                       std::uint64_t entity_id, const EntityAttrs& attrs) const;

    // Domain pruning check: whether this viewer can see this attr
    [[nodiscard]] bool visible(std::uint64_t viewer_id, std::uint64_t entity_id,
                               std::uint32_t attr_id, const EntityAttrs& attrs) const;

    std::uint32_t delta_attr_threshold_ = 128;
    GroupGate group_gate_;
};

}  // namespace apollo::game::attrsync
