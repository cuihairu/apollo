#pragma once
//
// EntityAttrs — per-entity attribute storage (attribute-sync §3.1).
//
// Write path: set(attr, v) → update values → append history → set dirty.
// Single writer: owned by the scene thread, no internal locking.
//

#include <cstdint>
#include <optional>
#include <unordered_map>

#include "apollo/game/attrsync/attr_domain.hpp"
#include "apollo/game/attrsync/change_history.hpp"

namespace apollo::game::attrsync {

class EntityAttrs {
public:
    // ── slice composite types (attribute-sync §2.2 mechanism layer) ──
    //
    // A composite attribute is a slice container: each slot is an independent sync unit
    // (dirty flags, sequence numbers, and delivery are all slot-granular). Composite-id
    // discipline (§7.1 wire: the high 16 bits of attr_id are the slot):
    //   composite id = (slot << 16) | base; slot 0 = the container length cell (i.e. base
    //   itself), data slots 1..max_slots.
    //
    // Composite ids flow straight through the existing values/dirty/history surface —
    // per-slot merging, ACK watermarks, thresholding, and snapshot assembly all come for
    // free; ascending attr_id output naturally satisfies "grow first, then write slots"
    // (the length cell = base sorts first).
    //
    // Discipline: a slice base id must be ≤ 0xFFFF and its slot space [base, (max<<16)|base]
    // exclusively owned (guaranteed by the contract layer; the declaration-side
    // slice_count/slice_type belongs to the contract batch — declare_slice is the
    // mechanism-layer registration). Shrink is final (overrun cell values erased); direct
    // writes to base are rejected (the sanctioned length entry point is set_slice_len;
    // direct writes would bypass the shrink linkage).

    static constexpr std::uint16_t kSliceLenSlot = 0;

    // Composite id → container coordinates (slot 0 = length cell); nullopt when it falls in no declared container space
    struct SliceCoord {
        std::uint32_t base;
        std::uint16_t slot;
    };

    explicit EntityAttrs(std::uint64_t entity_id, std::size_t history_capacity = 1024);

    // Set an attribute value (appends history + sets dirty); direct writes to a declared slice container's base are rejected
    void set(std::uint32_t attr_id, std::int64_t value);

    // Get an attribute value (returns 0 if unset)
    [[nodiscard]] std::int64_t get(std::uint32_t attr_id) const;

    // Batch set
    void set_all(const std::vector<std::pair<std::uint32_t, std::int64_t>>& attrs);

    // Dirty flag operations
    [[nodiscard]] bool is_dirty(std::uint32_t attr_id) const;
    void clear_dirty();
    [[nodiscard]] std::size_t dirty_count() const;

    // Read-only access to history (used by DeltaBuilder)
    [[nodiscard]] const ChangeHistory& history() const noexcept { return history_; }

    // Full current values (for snapshot payload assembly, §3.3)
    [[nodiscard]] const std::unordered_map<std::uint32_t, std::int64_t>& values() const noexcept {
        return values_;
    }

    // Attribute visibility domain (§2.2; undeclared = kPublic). Slice composite ids
    // inherit the base's domain (domains are declared per attribute, slots follow the base).
    void set_domain(std::uint32_t attr_id, AttrDomain domain) { domains_[attr_id] = domain; }
    [[nodiscard]] AttrDomain domain(std::uint32_t attr_id) const {
        const auto coord = slice_coord(attr_id);
        auto it = domains_.find(coord ? coord->base : attr_id);
        return (it != domains_.end()) ? it->second : AttrDomain::kPublic;
    }

    // Entity ID
    [[nodiscard]] std::uint64_t entity_id() const noexcept { return entity_id_; }

    // ── slice container surface ──

    // Mechanism-layer registration: declares base_attr as a slice container with data slots
    // 1..max_slots (re-declaring updates the cap). Produces no history entries (a declaration is not a change).
    void declare_slice(std::uint32_t base_attr, std::uint16_t max_slots) {
        slices_[base_attr] = max_slots;
    }
    [[nodiscard]] bool is_slice(std::uint32_t base_attr) const {
        return slices_.count(base_attr) != 0;
    }
    [[nodiscard]] std::uint16_t slice_max_slots(std::uint32_t base_attr) const {
        auto it = slices_.find(base_attr);
        return (it != slices_.end()) ? it->second : 0;
    }

    // Container length change (a sync op, appends history; rejected if > max or undeclared). Shrink is
    // final: overrun cell values are erased along with their dirty flags — the snapshot surface never
    // carries dead cells, and on the delta surface DeltaBuilder drops same-batch dead-cell entries
    // (server half of the §3.4 ordering exception).
    void set_slice_len(std::uint32_t base_attr, std::uint16_t len);

    // Container length (undeclared = 0; declared but never sized = 0)
    [[nodiscard]] std::uint16_t slice_len(std::uint32_t base_attr) const;

    // Slot write (validated: declared, slot >= 1 and <= current length; out-of-range rejected, no history touched)
    void set_slot(std::uint32_t base_attr, std::uint16_t slot, std::int64_t value);

    // Slot read (returns 0 if unset)
    [[nodiscard]] std::int64_t get_slot(std::uint32_t base_attr, std::uint16_t slot) const {
        return get(slice_slot_id(base_attr, slot));
    }

    // Composite-id decomposition: if it falls within any declared container space (slot 0..max) → coordinates
    [[nodiscard]] std::optional<SliceCoord> slice_coord(std::uint32_t attr_id) const;

    // Composite-id construction (slot 0 = base itself = length cell)
    [[nodiscard]] static std::uint32_t slice_slot_id(std::uint32_t base_attr,
                                                     std::uint16_t slot) {
        return (static_cast<std::uint32_t>(slot) << 16) | base_attr;
    }

private:
    // Raw write (appends history + sets dirty; no base direct-write guard) — shared by
    // set and set_slice_len
    void set_raw_(std::uint32_t attr_id, std::int64_t value);

    std::uint64_t entity_id_;
    ChangeHistory history_;
    std::unordered_map<std::uint32_t, std::int64_t> values_;
    std::unordered_map<std::uint32_t, bool> dirty_;
    std::unordered_map<std::uint32_t, AttrDomain> domains_;
    std::unordered_map<std::uint32_t, std::uint16_t> slices_;  // base → max_slots
};

}  // namespace apollo::game::attrsync
