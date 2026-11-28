#include "apollo/game/base/avatar.hpp"

namespace apollo::game::base {

Avatar::Avatar(std::uint64_t player_id)
    : player_id_(player_id) {
}

std::uint64_t Avatar::player_id() const noexcept {
    return player_id_;
}

AvatarState Avatar::state() const noexcept {
    return state_;
}

void Avatar::set_state(AvatarState state) noexcept {
    state_ = state;
}

const SessionBinding& Avatar::session_binding() const noexcept {
    return session_binding_;
}

void Avatar::bind_session(const SessionBinding& binding) {
    session_binding_ = binding;
}

void Avatar::unbind_session(std::uint64_t session_id) {
    if (session_binding_.session_id == session_id) {
        session_binding_ = {};
    }
}

const WorldAssignment& Avatar::world_assignment() const noexcept {
    return world_assignment_;
}

void Avatar::assign_world(const WorldAssignment& assignment) noexcept {
    world_assignment_ = assignment;
}

void Avatar::clear_world_assignment() noexcept {
    world_assignment_ = {};
}

std::uint32_t Avatar::home_zone_id() const noexcept {
    return home_zone_id_;
}

void Avatar::set_home_zone_id(std::uint32_t home_zone_id) noexcept {
    if (home_zone_id_ == home_zone_id) {
        return;
    }
    home_zone_id_ = home_zone_id;
    mark_dirty("home_zone_id");
}

void Avatar::set_journal(JournalFn journal) {
    journal_ = std::move(journal);
}

const Avatar::JournalFn& Avatar::journal() const noexcept {
    return journal_;
}

void Avatar::mark_dirty(std::string_view reason) {
    dirty_ = true;
    if (!reason.empty()) {
        dirty_reasons_.emplace_back(reason);
        if (journal_ != nullptr) {
            journal_(*this, reason);
        }
    }
}

bool Avatar::needs_save() const noexcept {
    return dirty_;
}

void Avatar::clear_dirty() noexcept {
    dirty_ = false;
    dirty_reasons_.clear();
}

const std::vector<std::string>& Avatar::dirty_reasons() const noexcept {
    return dirty_reasons_;
}

// ---- Long-lived state field model (P2-4): all four-domain changes call
// mark_dirty (any long-lived state change is dirty) ----

const std::vector<ItemStack>& Avatar::inventory() const noexcept {
    return inventory_;
}

bool Avatar::add_item(std::uint64_t item_id, std::uint64_t count) {
    if (item_id == 0 || count == 0) {
        return false;
    }
    for (auto& stack : inventory_) {
        if (stack.item_id == item_id) {
            stack.count += count;
            mark_dirty("inventory_add");
            return true;
        }
    }
    inventory_.push_back(ItemStack{item_id, count});
    mark_dirty("inventory_add");
    return true;
}

bool Avatar::remove_item(std::uint64_t item_id, std::uint64_t count) {
    if (item_id == 0 || count == 0) {
        return false;
    }
    for (auto it = inventory_.begin(); it != inventory_.end(); ++it) {
        if (it->item_id == item_id) {
            if (it->count < count) {
                return false;  // insufficient: reject whole request (no partial deduction)
            }
            it->count -= count;
            if (it->count == 0) {
                inventory_.erase(it);
            }
            mark_dirty("inventory_remove");
            return true;
        }
    }
    return false;  // no such item
}

std::uint64_t Avatar::equipment_at(std::size_t slot) const noexcept {
    return slot < kEquipSlotCount ? equipment_[slot] : 0;
}

bool Avatar::equip(std::size_t slot, std::uint64_t item_id) {
    if (slot >= kEquipSlotCount || item_id == 0) {
        return false;
    }
    equipment_[slot] = item_id;
    mark_dirty("equipment_change");
    return true;
}

bool Avatar::unequip(std::size_t slot) {
    if (slot >= kEquipSlotCount || equipment_[slot] == 0) {
        return false;  // empty slot: nothing to unequip
    }
    equipment_[slot] = 0;
    mark_dirty("equipment_change");
    return true;
}

void Avatar::set_quest_progress(std::uint64_t quest_id, std::uint64_t progress) {
    if (quest_id == 0) {
        return;
    }
    quests_[quest_id] = progress;
    mark_dirty("quest_progress");
}

std::uint64_t Avatar::quest_progress(std::uint64_t quest_id) const noexcept {
    auto it = quests_.find(quest_id);
    return it == quests_.end() ? 0 : it->second;
}

const std::unordered_map<std::uint64_t, std::uint64_t>& Avatar::quests() const noexcept {
    return quests_;
}

void Avatar::add_progress(std::string_view key, std::int64_t delta) {
    // Frozen read-only (P3-6 late input): Transferring = write authority already
    // handed to the new process (§9.2 (1)) — late business writes (settlement exp
    // included) neither enter the in-memory ledger (keeping it clean) nor mark it
    // dirty (an autoSave freeze that skipped saving would equal silently dropping
    // entries; the caller disposes per the SettlementLedger pending-entry contract).
    if (state_ == AvatarState::Transferring) {
        return;
    }
    if (key.empty() || delta == 0) {
        return;
    }
    progresses_[std::string(key)] += delta;
    mark_dirty("progress_add");
}

std::int64_t Avatar::progress(std::string_view key) const noexcept {
    auto it = progresses_.find(std::string(key));
    return it == progresses_.end() ? 0 : it->second;
}

const std::unordered_map<std::string, std::int64_t>& Avatar::progresses() const noexcept {
    return progresses_;
}

std::uint64_t Avatar::guild_id() const noexcept {
    return guild_id_;
}

void Avatar::set_guild_id(std::uint64_t guild_id) {
    if (guild_id_ == guild_id) {
        return;
    }
    guild_id_ = guild_id;
    mark_dirty("guild_change");
}

// ---- Settled-ID dedup ring (L132 settlement idempotency) ----

void Avatar::mark_settled(std::uint64_t settlement_id, std::int64_t score) {
    if (settlement_id == 0) {
        return;  // 0 = disabled (legacy contract: replay not tracked)
    }
    if (settled_scores_.count(settlement_id) != 0) {
        return;  // already recorded (the replay path never reaches mark; idempotency guard)
    }
    settled_scores_[settlement_id] = score;
    settled_order_.push_back(settlement_id);
    while (settled_order_.size() > kMaxSettledIds) {
        const auto evicted = settled_order_.front();
        settled_order_.pop_front();
        settled_scores_.erase(evicted);
    }
    mark_dirty("settlement_id");
}

bool Avatar::was_settled(std::uint64_t settlement_id) const noexcept {
    return settlement_id != 0 && settled_scores_.count(settlement_id) != 0;
}

std::int64_t Avatar::settled_score(std::uint64_t settlement_id) const noexcept {
    const auto it = settled_scores_.find(settlement_id);
    return it == settled_scores_.end() ? 0 : it->second;
}

const std::deque<std::uint64_t>& Avatar::settled_ids() const noexcept {
    return settled_order_;
}

void Avatar::restore_settled(const std::vector<std::uint64_t>& settlement_ids) {
    for (const auto id : settlement_ids) {
        if (id == 0 || settled_scores_.count(id) != 0) {
            continue;
        }
        settled_scores_[id] = 0;  // score is in-memory only; load seeding carries IDs only
        settled_order_.push_back(id);
    }
    while (settled_order_.size() > kMaxSettledIds) {
        const auto evicted = settled_order_.front();
        settled_order_.pop_front();
        settled_scores_.erase(evicted);
    }
    // No dirty mark: the profile is the source of truth (the caller calls
    // clear_dirty afterwards)
}

} // namespace apollo::game::base
