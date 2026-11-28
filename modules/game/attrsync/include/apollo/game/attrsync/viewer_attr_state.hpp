#pragma once
//
// ViewerAttrState — per-viewer attribute-sync watermark (attribute-sync §3.1).
//
// Each (viewer, entity) pair maintains acked_seq: the entity seq the client has
// confirmed receiving. delta = history[(acked_seq, world_seq]] — the basis for
// deciding snapshot switchover.
//
// Single-writer contract: owned by the scene thread, no internal locking.
//

#include <cstdint>
#include <unordered_map>

namespace apollo::game::attrsync {

class ViewerAttrState {
public:
    // Set a viewer's acked_seq for an entity
    void set_acked(std::uint64_t entity_id, std::uint64_t seq);

    // Get acked_seq (returns 0 if unset)
    [[nodiscard]] std::uint64_t acked_seq(std::uint64_t entity_id) const;

    // Remove an entity's record
    void remove(std::uint64_t entity_id);

    // Whether the entity is registered (registered counts as in view; set_acked(0) also registers)
    [[nodiscard]] bool tracked(std::uint64_t entity_id) const;

    // Number of registered entities
    [[nodiscard]] std::size_t size() const noexcept { return acked_.size(); }

private:
    std::unordered_map<std::uint64_t, std::uint64_t> acked_;
};

}  // namespace apollo::game::attrsync
