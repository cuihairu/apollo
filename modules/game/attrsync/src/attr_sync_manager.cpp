#include "apollo/game/attrsync/attr_sync_manager.hpp"

#include <utility>

namespace apollo::game::attrsync {

// ---- Entity registration ----

void AttrSyncManager::register_entity(std::uint64_t entity_id) {
    entities_.try_emplace(entity_id, entity_id);
}

bool AttrSyncManager::has_entity(std::uint64_t entity_id) const {
    return entities_.count(entity_id) > 0;
}

// ---- Attribute write path ----

void AttrSyncManager::set_attribute(std::uint64_t entity_id, std::uint32_t attr_id,
                                     std::int64_t value) {
    auto it = entities_.find(entity_id);
    if (it == entities_.end()) {
        return;  // silently ignore unregistered entities
    }
    if (attr_hook_) {  // §5.2 zero cost when idle: nothing is recorded without a hook
        record_pending(entity_id, attr_id, it->second.get(attr_id), value);
    }
    it->second.set(attr_id, value);
    if (change_sink_) {
        change_sink_(entity_id, attr_id, value);
    }
}

void AttrSyncManager::set_change_sink(ChangeSink sink) {
    change_sink_ = std::move(sink);
}

// ---- §5.1 attribute hook window ----

void AttrSyncManager::set_attr_hook(AttrHook hook) {
    attr_hook_ = std::move(hook);
}

void AttrSyncManager::record_pending(std::uint64_t entity, std::uint32_t attr,
                                     std::int64_t old_value, std::int64_t new_value) {
    const std::uint64_t key = pending_key(entity, attr);
    auto pit = pending_index_.find(key);
    if (pit != pending_index_.end()) {
        pending_order_[pit->second].new_value = new_value;  // preserve first-old
        return;
    }
    pending_index_.emplace(key, pending_order_.size());
    pending_order_.push_back(HookChange{entity, attr, old_value, new_value});
}

void AttrSyncManager::apply_attr_hook() {
    if (!attr_hook_ || pending_order_.empty()) {
        return;
    }
    std::vector<HookChange> changes;
    changes.swap(pending_order_);
    pending_index_.clear();
    attr_hook_(changes);
    for (const auto& ch : changes) {
        auto it = entities_.find(ch.entity);
        if (it == entities_.end()) {
            continue;
        }
        if (it->second.get(ch.attr_id) == ch.new_value) {
            continue;  // not revised: off-whitelist / skipped by budget / error kept old value / nil
        }
        // Revisions go through the regular write path (values + dirty + history + sink); no re-entry into the pending set.
        it->second.set(ch.attr_id, ch.new_value);
        if (change_sink_) {
            change_sink_(ch.entity, ch.attr_id, ch.new_value);
        }
    }
}

// ---- Domain projection (§2.2) ----

void AttrSyncManager::set_attr_domain(std::uint64_t entity_id, std::uint32_t attr_id,
                                      AttrDomain domain) {
    auto it = entities_.find(entity_id);
    if (it == entities_.end()) {
        return;  // silently ignore unregistered entities
    }
    it->second.set_domain(attr_id, domain);
}

void AttrSyncManager::set_group_gate(DeltaBuilder::GroupGate gate) {
    group_gate_ = std::move(gate);
}

std::int64_t AttrSyncManager::get_attribute(std::uint64_t entity_id, std::uint32_t attr_id) const {
    auto it = entities_.find(entity_id);
    return (it != entities_.end()) ? it->second.get(attr_id) : 0;
}

// ---- AOI event wiring ----

void AttrSyncManager::on_viewer_enter(std::uint64_t viewer, std::uint64_t entity_id) {
    auto eit = entities_.find(entity_id);
    if (eit == entities_.end()) {
        return;
    }
    viewers_[viewer].set_acked(entity_id, 0);
    viewers_[viewer].set_acked(entity_id, eit->second.history().world_seq());
    eit->second.clear_dirty();
}

std::vector<AttrSyncFrame> AttrSyncManager::on_viewer_enter_collect(std::uint64_t viewer,
                                                                      std::uint64_t entity_id) {
    std::vector<AttrSyncFrame> frames;
    auto eit = entities_.find(entity_id);
    if (eit == entities_.end()) {
        return frames;
    }

    // Create ViewerState (re-entering view = clear and reset; per §6 deferred recycling is up to the caller, so rebuild directly here)
    viewers_[viewer].set_acked(entity_id, 0);

    // Snapshot frame (DeltaBuilder returns is_snapshot=true for acked=0; domain pruning §2.2)
    DeltaBuilder builder;
    if (group_gate_) {
        builder.set_group_gate(group_gate_);
    }
    frames.push_back(builder.build(entity_id, viewer, eit->second, viewers_[viewer]));

    // Snapshot means advance: push the peer's progress straight to the current seq (§3.3 snapshot semantics)
    viewers_[viewer].set_acked(entity_id, eit->second.history().world_seq());

    // Clear dirty (the snapshot already contains all current values)
    eit->second.clear_dirty();

    return frames;
}

void AttrSyncManager::on_viewer_leave(std::uint64_t viewer, std::uint64_t entity_id) {
    auto vit = viewers_.find(viewer);
    if (vit != viewers_.end()) {
        vit->second.remove(entity_id);
    }
}

bool AttrSyncManager::has_viewer(std::uint64_t viewer, std::uint64_t entity_id) const {
    auto vit = viewers_.find(viewer);
    if (vit == viewers_.end()) {
        return false;
    }
    // An entry in acked_ counts as in-view (set_acked(0) also registers)
    return vit->second.tracked(entity_id);
}

// ---- Broadcast tick collection ----

std::vector<AttrSyncFrame> AttrSyncManager::collect(std::uint64_t viewer, std::uint64_t entity_id) {
    std::vector<AttrSyncFrame> frames;
    auto eit = entities_.find(entity_id);
    auto vit = viewers_.find(viewer);
    if (eit == entities_.end() || vit == viewers_.end()) {
        return frames;
    }
    if (!vit->second.tracked(entity_id)) {
        return frames;
    }

    DeltaBuilder builder;
    if (group_gate_) {
        builder.set_group_gate(group_gate_);
    }
    auto key = pair_key(viewer, entity_id);

    // ACK timeout downgrade (§3.3): silence >= threshold → snapshot reset each tick until an ACK arrives
    auto sit = silent_ticks_.find(key);
    if (sit != silent_ticks_.end() && sit->second >= ack_timeout_ticks_) {
        // Reset the watermark to zero → build takes the true snapshot path (full current values + domain pruning + base_seq=world_seq)
        vit->second.set_acked(entity_id, 0);
        frames.push_back(builder.build(entity_id, viewer, eit->second, vit->second));
        // Snapshot means advance (peer progress pushed to current seq); keep the silence count —
        // the downgraded state persists until an ACK arrives (self-healing path §3.3)
        vit->second.set_acked(entity_id, eit->second.history().world_seq());
        eit->second.clear_dirty();
        return frames;
    }

    frames.push_back(builder.build(entity_id, viewer, eit->second, vit->second));

    // Delta packed: advance the watermark (send success != ack, but this layer advances on "packed";
    // loss and retransmission are handled by the upper reliable channel, with snapshot switchover as a backstop)
    if (!frames.back().is_snapshot && !frames.back().deltas.empty()) {
        vit->second.set_acked(entity_id, frames.back().base_seq + frames.back().deltas.size());
        eit->second.clear_dirty();
    }

    // Increment the silence count (regardless of changes, collect means one tick)
    silent_ticks_[key]++;

    return frames;
}

// ---- Read-only collection (for scheduler pre-check) ----

std::vector<AttrSyncFrame> AttrSyncManager::peek(std::uint64_t viewer, std::uint64_t entity_id) {
    std::vector<AttrSyncFrame> frames;
    auto eit = entities_.find(entity_id);
    auto vit = viewers_.find(viewer);
    if (eit == entities_.end() || vit == viewers_.end()) {
        return frames;
    }
    if (!vit->second.tracked(entity_id)) {
        return frames;
    }
    DeltaBuilder builder;
    if (group_gate_) {
        builder.set_group_gate(group_gate_);
    }
    frames.push_back(builder.build(entity_id, viewer, eit->second, vit->second));
    return frames;
}

// ---- ACK timeout downgrade ----

bool AttrSyncManager::is_degraded(std::uint64_t viewer, std::uint64_t entity_id) const {
    auto it = silent_ticks_.find(pair_key(viewer, entity_id));
    return it != silent_ticks_.end() && it->second >= ack_timeout_ticks_;
}

// ---- ACK ----

void AttrSyncManager::ack(std::uint64_t viewer, std::uint64_t entity_id, std::uint64_t seq) {
    auto vit = viewers_.find(viewer);
    if (vit != viewers_.end()) {
        vit->second.set_acked(entity_id, seq);
    }
    // ACK arrived → clear the silence count
    silent_ticks_[pair_key(viewer, entity_id)] = 0;
}

// ---- Internal access ----

const EntityAttrs& AttrSyncManager::entity_attrs(std::uint64_t entity_id) const {
    return entities_.at(entity_id);
}

}  // namespace apollo::game::attrsync
