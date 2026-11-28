#include "apollo/game/social/party.hpp"

#include <utility>

namespace apollo::game::social {

Party::Party(std::uint64_t party_id)
    : party_id_(party_id) {
}

std::uint64_t Party::party_id() const noexcept {
    return party_id_;
}

std::uint64_t Party::leader_player_id() const noexcept {
    return leader_player_id_;
}

const std::vector<std::uint64_t>& Party::members() const noexcept {
    return members_;
}

std::size_t Party::member_count() const noexcept {
    return members_.size();
}

bool Party::has_member(std::uint64_t player_id) const noexcept {
    return member_index_.count(player_id) != 0;
}

bool Party::empty() const noexcept {
    return members_.empty();
}

bool Party::add_member(std::uint64_t player_id) {
    if (members_.size() >= kMaxMembers) {
        return false;  // full roster: reject
    }
    if (member_index_.count(player_id) != 0) {
        return false;  // duplicate join: reject
    }
    if (members_.empty()) {
        leader_player_id_ = player_id;  // first member becomes leader
    }
    member_index_.emplace(player_id, members_.size());
    members_.push_back(player_id);
    return true;
}

bool Party::leave(std::uint64_t player_id) {
    auto it = member_index_.find(player_id);
    if (it == member_index_.end()) {
        return false;
    }
    const auto pos = it->second;
    members_.erase(members_.begin() + static_cast<std::ptrdiff_t>(pos));
    member_index_.erase(it);
    for (auto i = pos; i < members_.size(); ++i) {
        member_index_[members_[i]] = i;
    }
    if (player_id == leader_player_id_ && !members_.empty()) {
        leader_player_id_ = members_.front();  // leader leaving hands over to the earliest member
    }
    return true;
}

bool Party::kick(std::uint64_t target_player_id, std::uint64_t requester_player_id) {
    if (requester_player_id != leader_player_id_) {
        return false;  // only the leader may kick
    }
    if (target_player_id == requester_player_id) {
        return false;  // kicking oneself goes through leave (separate
                       // semantics: kick is the leader acting on another)
    }
    return leave(target_player_id);
}

bool Party::transfer_leader(std::uint64_t new_leader_player_id) {
    if (new_leader_player_id == leader_player_id_) {
        return false;
    }
    if (!has_member(new_leader_player_id)) {
        return false;  // the new leader must be a member on the roster
    }
    leader_player_id_ = new_leader_player_id;
    return true;
}

Party* PartyManager::create(std::uint64_t party_id, std::uint64_t leader_player_id) {
    if (by_id_.count(party_id) != 0) {
        return nullptr;  // duplicate id: reject
    }
    parties_.push_back(std::make_unique<Party>(party_id));
    const auto pos = parties_.size() - 1;
    parties_[pos]->add_member(leader_player_id);  // the leader is the first member
    by_id_.emplace(party_id, pos);
    return parties_[pos].get();
}

bool PartyManager::disband(std::uint64_t party_id, std::uint64_t requester_player_id) {
    auto it = by_id_.find(party_id);
    if (it == by_id_.end()) {
        return false;
    }
    const auto pos = it->second;
    if (parties_[pos]->leader_player_id() != requester_player_id) {
        return false;  // only the leader may disband
    }
    parties_.erase(parties_.begin() + static_cast<std::ptrdiff_t>(pos));
    by_id_.erase(it);
    for (auto i = pos; i < parties_.size(); ++i) {
        by_id_[parties_[i]->party_id()] = i;
    }
    return true;
}

Party* PartyManager::find(std::uint64_t party_id) const noexcept {
    auto it = by_id_.find(party_id);
    return it == by_id_.end() ? nullptr : parties_[it->second].get();
}

std::size_t PartyManager::party_count() const noexcept {
    return parties_.size();
}

} // namespace apollo::game::social
