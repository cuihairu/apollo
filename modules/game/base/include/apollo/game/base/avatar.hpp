#pragma once

#include "apollo/game/base/world_assignment.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace apollo::game::base {

enum class AvatarState : std::uint8_t {
    Loading = 0,
    Online,
    Transferring,
    Disconnected,
    Saving,
    Offline,
};

struct SessionBinding {
    std::uint64_t session_id = 0;
    std::uint32_t gateway_id = 0;
    std::string gateway_addr;
    std::int64_t bind_time_ms = 0;
    // Session-binding generation (L116 first slice of field typing; 913/918
    // session_version same source): incremented on rebind of the same session (the
    // gateway preserves session reconnect-rebind +1), 1 for a new session; 0 =
    // legacy peer undeclared (wire field absent, decoded to default) — the intake
    // surface accepts it as-is without inference.
    std::uint64_t session_version = 0;

    [[nodiscard]] bool is_bound() const noexcept {
        return session_id != 0;
    }

    [[nodiscard]] bool operator==(const SessionBinding&) const noexcept = default;
};

// ItemStack: inventory item slot (P2-4 long-lived state field model; object-model
// delta list #1 — the Inventory branch of the charter's six fields
// Inventory/Equipment/Quest/Progress/Social/Guild)
struct ItemStack {
    std::uint64_t item_id = 0;
    std::uint64_t count = 0;

    [[nodiscard]] bool operator==(const ItemStack&) const noexcept = default;
};

class Avatar {
public:
    explicit Avatar(std::uint64_t player_id);

    [[nodiscard]] std::uint64_t player_id() const noexcept;
    [[nodiscard]] AvatarState state() const noexcept;
    void set_state(AvatarState state) noexcept;

    [[nodiscard]] const SessionBinding& session_binding() const noexcept;
    void bind_session(const SessionBinding& binding);
    void unbind_session(std::uint64_t session_id);

    [[nodiscard]] const WorldAssignment& world_assignment() const noexcept;
    void assign_world(const WorldAssignment& assignment) noexcept;
    void clear_world_assignment() noexcept;

    // Home Zone residence (term-contract §1.1): assigned at login, never migrated
    // by scene switches; 0 means unassigned (login-flow placement: called once
    // after login-flow assignment)
    [[nodiscard]] std::uint32_t home_zone_id() const noexcept;
    void set_home_zone_id(std::uint32_t home_zone_id) noexcept;

    // ---- Long-lived state field model (P2-4; object-model delta list #1 closed
    // out) ----
    // Contract landing point for the charter §6 first-class player object field
    // surface: carriers = persistent Avatar + runtime Avatar; all four-domain
    // changes call mark_dirty (any long-lived state change is dirty, persisted via
    // SaveQueue/write-behind). Item/quest IDs use raw uint64 (matching this
    // class's style; strong typing added later if the gameplay batch needs it).

    // Inventory: counts merge for the same id; insufficient deduction is rejected
    // whole (no partial deduction)
    [[nodiscard]] const std::vector<ItemStack>& inventory() const noexcept;
    bool add_item(std::uint64_t item_id, std::uint64_t count);
    bool remove_item(std::uint64_t item_id, std::uint64_t count);

    // Equipment: fixed slots (6 in the skeleton; slot semantics table comes with
    // the equipment gameplay batch); empty slot = 0
    static constexpr std::size_t kEquipSlotCount = 6;
    [[nodiscard]] std::uint64_t equipment_at(std::size_t slot) const noexcept;
    bool equip(std::size_t slot, std::uint64_t item_id);
    bool unequip(std::size_t slot);

    // Quest: quest_id → progress value (generic counter in the skeleton; quest
    // definition surface comes with the quest gameplay batch)
    void set_quest_progress(std::uint64_t quest_id, std::uint64_t progress);
    [[nodiscard]] std::uint64_t quest_progress(std::uint64_t quest_id) const noexcept;
    [[nodiscard]] const std::unordered_map<std::uint64_t, std::uint64_t>& quests() const noexcept;

    // Progress: generic growth key-value accumulation (exp/currency/reputation,
    // etc.; battle settlement lands on the "exp" key via AvatarRewardSink — the
    // real wiring outlet for rewards landing one-way on the Avatar)
    void add_progress(std::string_view key, std::int64_t delta);
    [[nodiscard]] std::int64_t progress(std::string_view key) const noexcept;
    [[nodiscard]] const std::unordered_map<std::string, std::int64_t>& progresses() const noexcept;

    // Social: guild membership (0 = no guild; the Guild object and management live
    // in the social module, Avatar records only ownership — the social long-lived
    // state landing point after the "contract acknowledges only the player face
    // of Avatar" revision)
    [[nodiscard]] std::uint64_t guild_id() const noexcept;
    void set_guild_id(std::uint64_t guild_id);

    // Settled-ID dedup ring (L132 settlement idempotency: on the Base side, a
    // replay after a lost receipt for the same settlement ID is not double-counted).
    // Key = stable gameplay/settlement ID (unchanged across retries and lost-receipt
    // replays); the ring is bounded (kMaxSettledIds entries, oldest evicted) — the
    // retry window is far shorter than the ring width, and it is seeded across
    // restarts from the profile (settledIds are persisted with the profile, in the
    // same durable unit as exp accounting → a retry hit is admitted and not
    // double-counted, exactly-once). mark_settled changes are dirty (mark_dirty)
    // and persisted via SaveQueue.
    static constexpr std::size_t kMaxSettledIds = 128;
    void mark_settled(std::uint64_t settlement_id, std::int64_t score);
    [[nodiscard]] bool was_settled(std::uint64_t settlement_id) const noexcept;
    // Accounted score (for receipt replay / triage; unrecorded = 0)
    [[nodiscard]] std::int64_t settled_score(std::uint64_t settlement_id) const noexcept;
    // Full set of settled IDs (persistence write-back surface; order = accounting
    // order)
    [[nodiscard]] const std::deque<std::uint64_t>& settled_ids() const noexcept;

    // Dirty-data journal hook (P0-2, object-model O-1/O-4): on Avatar changes the
    // injected callback is invoked (persistence responsibility stays on the Base
    // side, hooked to SaveQueue at P0-4; this point guarantees only the contract
    // "report that a change happened"). The callback runs synchronously on the
    // mark_dirty call chain. Returning false means this report was not consumed
    // (the caller decides whether to keep it as-is).
    using JournalFn = std::function<bool(const Avatar& avatar, std::string_view reason)>;
    void set_journal(JournalFn journal);
    [[nodiscard]] const JournalFn& journal() const noexcept;

    void mark_dirty(std::string_view reason);
    [[nodiscard]] bool needs_save() const noexcept;
    void clear_dirty() noexcept;
    [[nodiscard]] const std::vector<std::string>& dirty_reasons() const noexcept;

    // Settled-ring load seeding (same contract as home_zone_id): profile →
    // anchor, no dirty mark (the caller calls clear_dirty afterwards — the
    // profile is the source of truth and write-back creates no delta)
    void restore_settled(const std::vector<std::uint64_t>& settlement_ids);

private:
    std::uint64_t player_id_ = 0;
    std::uint32_t home_zone_id_ = 0;
    JournalFn journal_ = nullptr;
    AvatarState state_ = AvatarState::Loading;
    SessionBinding session_binding_{};
    WorldAssignment world_assignment_{};

    // Long-lived-state four domains + social ownership (P2-4)
    std::vector<ItemStack> inventory_;
    std::array<std::uint64_t, kEquipSlotCount> equipment_{};
    std::unordered_map<std::uint64_t, std::uint64_t> quests_;
    std::unordered_map<std::string, std::int64_t> progresses_;
    std::uint64_t guild_id_ = 0;

    // Settled-ID dedup ring (L132): ring order preserves accounting order
    // (oldest evicted first); score is in-memory only (load seeding carries IDs
    // only — retries need only IDs for dedup, the score is re-fetched from the
    // World ledger)
    std::deque<std::uint64_t> settled_order_;
    std::unordered_map<std::uint64_t, std::int64_t> settled_scores_;

    bool dirty_ = false;
    std::vector<std::string> dirty_reasons_;
};

} // namespace apollo::game::base
