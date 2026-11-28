#pragma once
//
// AttrSyncManager — per-viewer delta pipeline integration (attribute-sync §3.2/§4.1).
//
// Responsibilities:
//   - Per-entity EntityAttrs (attribute storage + ChangeHistory)
//   - Per (viewer, entity) ViewerAttrState (acked_seq watermark)
//   - AOI Enter → create ViewerState + snapshot; AOI Leave → recycle
//   - Broadcast tick → collect per-viewer delta frames
//   - ACK → advance acked_seq
//
// Single writer: owned by the scene thread, no internal locking.
//

#include <cstdint>
#include <functional>
#include <unordered_map>

#include "apollo/game/attrsync/delta_builder.hpp"
#include "apollo/game/attrsync/entity_attrs.hpp"

namespace apollo::game::attrsync {

class AttrSyncManager {
public:
    // ---- Entity registration ----
    void register_entity(std::uint64_t entity_id);
    [[nodiscard]] bool has_entity(std::uint64_t entity_id) const;

    // ---- Attribute write path ----
    void set_attribute(std::uint64_t entity_id, std::uint32_t attr_id, std::int64_t value);
    [[nodiscard]] std::int64_t get_attribute(std::uint64_t entity_id, std::uint32_t attr_id) const;

    // ---- §8.2 post-write journal hook ----
    // Attribute change callback (fired after each successful set_attribute), for the host to wire into PersistJournal
    using ChangeSink = std::function<void(std::uint64_t entity_id,
                                          std::uint32_t attr_id,
                                          std::int64_t value)>;
    void set_change_sink(ChangeSink sink);
    void clear_change_sink() { change_sink_ = nullptr; }

    // ---- §5.1 attribute hook window (scripting-lua §5.1: after dirty is set, before collect) ----
    // Injection-style: attrsync does not depend on the script module — the window implementation
    // (whitelist / budget / error isolation) is injected as a host adapter (ScriptRuntime::run_attr_hook_window).
    struct HookChange {
        std::uint64_t entity;
        std::uint32_t attr_id;
        std::int64_t old_value;
        std::int64_t new_value;
    };
    using AttrHook = std::function<void(std::vector<HookChange>&)>;

    void set_attr_hook(AttrHook hook);
    void clear_attr_hook() {
        attr_hook_ = nullptr;
        pending_order_.clear();
        pending_index_.clear();
    }

    // Window execution: this tick's write set (deduplicated per (entity,attr) as first-old/last-new)
    // → invoke the injected hook → revised values land in storage+history+sink via the regular write
    // path (not re-entering the window, preventing a re-entry loop).
    // Zero cost when idle with no hook; idempotent within the same tick (the change set is emptied once taken).
    void apply_attr_hook();

    // ---- Domain projection (§2.2) ----
    // Attribute visibility domain (unregistered entities silently ignored; undeclared = kPublic)
    void set_attr_domain(std::uint64_t entity_id, std::uint32_t attr_id, AttrDomain domain);
    // Team/guild domain membership check (unset = those two domains are invisible)
    void set_group_gate(DeltaBuilder::GroupGate gate);

    // ---- AOI event wiring (§4.1) ----
    // Viewer enters an entity's view: create ViewerState (no frames assembled; snapshots come from the collect surface)
    void on_viewer_enter(std::uint64_t viewer, std::uint64_t entity_id);
    // Viewer enters an entity's view: create ViewerState + return the snapshot frame
    std::vector<AttrSyncFrame> on_viewer_enter_collect(std::uint64_t viewer, std::uint64_t entity_id);
    // Viewer leaves an entity's view: recycle ViewerState
    void on_viewer_leave(std::uint64_t viewer, std::uint64_t entity_id);

    // ---- Queries ----
    [[nodiscard]] bool has_viewer(std::uint64_t viewer, std::uint64_t entity_id) const;

    // ---- Broadcast tick collection (§3.2) ----
    // Returns per-viewer delta frames (empty = no changes)
    [[nodiscard]] std::vector<AttrSyncFrame> collect(std::uint64_t viewer, std::uint64_t entity_id);
    // Read-only collection: does not advance acked_seq or clear dirty (for scheduler pre-checks)
    [[nodiscard]] std::vector<AttrSyncFrame> peek(std::uint64_t viewer, std::uint64_t entity_id);

    // ---- ACK (§3.2 step 4) ----
    void ack(std::uint64_t viewer, std::uint64_t entity_id, std::uint64_t seq);

    // ---- ACK timeout downgrade (§3.3) ----
    // Configure the ACK timeout tick count (default 3)
    void set_ack_timeout_ticks(std::uint64_t ticks) { ack_timeout_ticks_ = ticks; }
    // Query whether (viewer, entity) is in the downgraded state
    [[nodiscard]] bool is_degraded(std::uint64_t viewer, std::uint64_t entity_id) const;

    // ---- Internal access (testing) ----
    [[nodiscard]] const EntityAttrs& entity_attrs(std::uint64_t entity_id) const;

private:
    static std::uint64_t pair_key(std::uint64_t viewer, std::uint64_t entity_id) {
        return (viewer << 32) | (entity_id & 0xFFFFFFFFull);
    }

    std::unordered_map<std::uint64_t, EntityAttrs> entities_;
    // (viewer, entity) → ViewerAttrState flattened into a single key
    std::unordered_map<std::uint64_t, ViewerAttrState> viewers_;
    // (viewer, entity) → collect ticks since the last ACK
    std::unordered_map<std::uint64_t, std::uint64_t> silent_ticks_;
    std::uint64_t ack_timeout_ticks_ = 3;
    ChangeSink change_sink_;
    DeltaBuilder::GroupGate group_gate_;

    // §5.1 hook window: injected implementation + pending change set (write order preserved + (entity,attr) dedup index)
    AttrHook attr_hook_;
    std::vector<HookChange> pending_order_;
    std::unordered_map<std::uint64_t, std::size_t> pending_index_;
    static std::uint64_t pending_key(std::uint64_t entity, std::uint32_t attr) {
        return (entity << 32) | attr;
    }
    void record_pending(std::uint64_t entity, std::uint32_t attr,
                        std::int64_t old_value, std::int64_t new_value);
};

}  // namespace apollo::game::attrsync
