#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace apollo::game::social {

// Guild (a guild -- contract: the social face belongs to Avatar long-term
// state, the social extension of player-object-model §1 "cross-scene anchors,
// inventory/growth and other long-lived state"; object-model §2.9 audit: the
// code did not exist before, the P2-4 skeleton landed it).
//
// Ownership domain: baseappmgr (cross-Zone persistent object, per improvement
// plan P2-4 "Guild/Party objects (baseappmgr domain or Zone domain)" -- a
// guild's lifetime is independent of members' sessions, so it belongs to the
// persistent domain; the process shape lands with P3). Members are accounted
// as bare player_ids (aligned with the Avatar style); ownership write-back is
// synchronized to Avatar by the caller (avatar.set_guild_id).
class Guild {
public:
    static constexpr std::size_t kMaxMembers = 100;  // skeleton capacity (expansion follows the gameplay batch)

    Guild(std::uint64_t guild_id, std::string name, std::uint64_t leader_player_id);

    [[nodiscard]] std::uint64_t guild_id() const noexcept;
    [[nodiscard]] const std::string& name() const noexcept;
    [[nodiscard]] std::uint64_t leader_player_id() const noexcept;
    [[nodiscard]] const std::vector<std::uint64_t>& members() const noexcept;
    [[nodiscard]] std::size_t member_count() const noexcept;
    [[nodiscard]] bool has_member(std::uint64_t player_id) const noexcept;

    // Minimum CRUD (P2 exit criterion ④): full/duplicate joins are rejected;
    // the leader cannot be removed (leaving requires transfer_leader first or
    // a manager disband -- the single-decider invariant)
    bool add_member(std::uint64_t player_id);
    bool remove_member(std::uint64_t player_id);
    bool transfer_leader(std::uint64_t new_leader_player_id);  // must be a member on the roster

private:
    std::uint64_t guild_id_ = 0;
    std::string name_;
    std::uint64_t leader_player_id_ = 0;
    std::vector<std::uint64_t> members_;  // order-preserving (join order observable)
    std::unordered_map<std::uint64_t, std::size_t> member_index_;
};

// GuildManager: guild_id/name are both unique (ruled at the create entry);
// skeleton-era in-process set, with the persistence landing point following
// the Avatar archival extension batch of the P1-4 stack.
class GuildManager {
public:
    // duplicate id/name is rejected (returns nullptr with no side effects)
    Guild* create(std::uint64_t guild_id, std::string name, std::uint64_t leader_player_id);
    // only the leader may disband; disbanding destroys the object (clearing
    // member ownership is written back to Avatar by the caller)
    bool disband(std::uint64_t guild_id, std::uint64_t requester_player_id);
    [[nodiscard]] Guild* find(std::uint64_t guild_id) const noexcept;
    [[nodiscard]] Guild* find_by_name(std::string_view name) const noexcept;
    [[nodiscard]] std::size_t guild_count() const noexcept;

private:
    std::vector<std::unique_ptr<Guild>> guilds_;
    std::unordered_map<std::uint64_t, std::size_t> by_id_;
    std::unordered_map<std::string, std::size_t> by_name_;
};

} // namespace apollo::game::social
