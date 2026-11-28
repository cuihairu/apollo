#include "apollo/game/social/guild.hpp"

#include <algorithm>
#include <utility>

namespace apollo::game::social {

Guild::Guild(std::uint64_t guild_id, std::string name, std::uint64_t leader_player_id)
    : guild_id_(guild_id)
    , name_(std::move(name))
    , leader_player_id_(leader_player_id) {
    // The founder is the first member (the leader must be a member -- the
    // precondition invariant of transfer_leader)
    members_.push_back(leader_player_id_);
    member_index_.emplace(leader_player_id_, 0);
}

std::uint64_t Guild::guild_id() const noexcept {
    return guild_id_;
}

const std::string& Guild::name() const noexcept {
    return name_;
}

std::uint64_t Guild::leader_player_id() const noexcept {
    return leader_player_id_;
}

const std::vector<std::uint64_t>& Guild::members() const noexcept {
    return members_;
}

std::size_t Guild::member_count() const noexcept {
    return members_.size();
}

bool Guild::has_member(std::uint64_t player_id) const noexcept {
    return member_index_.count(player_id) != 0;
}

bool Guild::add_member(std::uint64_t player_id) {
    if (members_.size() >= kMaxMembers) {
        return false;  // full roster: reject
    }
    if (member_index_.count(player_id) != 0) {
        return false;  // duplicate join: reject
    }
    member_index_.emplace(player_id, members_.size());
    members_.push_back(player_id);
    return true;
}

bool Guild::remove_member(std::uint64_t player_id) {
    if (player_id == leader_player_id_) {
        return false;  // the leader cannot be removed (transfer_leader or
                       // disband first)
    }
    auto it = member_index_.find(player_id);
    if (it == member_index_.end()) {
        return false;
    }
    const auto pos = it->second;
    members_.erase(members_.begin() + static_cast<std::ptrdiff_t>(pos));
    member_index_.erase(it);
    // Backfill the tail indices (index maintenance for order-preserving erase)
    for (auto i = pos; i < members_.size(); ++i) {
        member_index_[members_[i]] = i;
    }
    return true;
}

bool Guild::transfer_leader(std::uint64_t new_leader_player_id) {
    if (new_leader_player_id == leader_player_id_) {
        return false;  // self-transfer is meaningless: reject
    }
    if (!has_member(new_leader_player_id)) {
        return false;  // the new leader must be a member on the roster
    }
    leader_player_id_ = new_leader_player_id;
    return true;
}

Guild* GuildManager::create(std::uint64_t guild_id, std::string name,
                            std::uint64_t leader_player_id) {
    if (by_id_.count(guild_id) != 0 || by_name_.count(name) != 0) {
        return nullptr;  // duplicate id/name: reject
    }
    guilds_.push_back(std::make_unique<Guild>(guild_id, std::move(name), leader_player_id));
    const auto pos = guilds_.size() - 1;
    by_id_.emplace(guild_id, pos);
    by_name_.emplace(guilds_[pos]->name(), pos);
    return guilds_[pos].get();
}

bool GuildManager::disband(std::uint64_t guild_id, std::uint64_t requester_player_id) {
    auto it = by_id_.find(guild_id);
    if (it == by_id_.end()) {
        return false;
    }
    const auto pos = it->second;
    if (guilds_[pos]->leader_player_id() != requester_player_id) {
        return false;  // only the leader may disband
    }
    by_name_.erase(guilds_[pos]->name());
    guilds_.erase(guilds_.begin() + static_cast<std::ptrdiff_t>(pos));
    by_id_.erase(it);
    // Backfill the tail indices
    for (auto i = pos; i < guilds_.size(); ++i) {
        by_id_[guilds_[i]->guild_id()] = i;
        by_name_[guilds_[i]->name()] = i;
    }
    return true;
}

Guild* GuildManager::find(std::uint64_t guild_id) const noexcept {
    auto it = by_id_.find(guild_id);
    return it == by_id_.end() ? nullptr : guilds_[it->second].get();
}

Guild* GuildManager::find_by_name(std::string_view name) const noexcept {
    auto it = by_name_.find(std::string(name));
    return it == by_name_.end() ? nullptr : guilds_[it->second].get();
}

std::size_t GuildManager::guild_count() const noexcept {
    return guilds_.size();
}

} // namespace apollo::game::social
