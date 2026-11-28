#pragma once

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace apollo::game::social {

// Party (a party -- contract: the social face belongs to the volatile branch
// of Avatar long-term state: a party's lifetime is bound to a session and does
// not survive across sessions, unlike Guild's persistent domain). Ownership
// domain: Zone (partying is a prerequisite for scene gameplay; the process
// shape lands with P3).
//
// Leader semantics: the first member is the leader; when the leader leaves or
// kicks themselves, leadership passes to the earliest member (a leaderless
// party is not allowed); when the last member leaves, the party dies naturally
// (reclaimed by the manager).
class Party {
public:
    static constexpr std::size_t kMaxMembers = 5;  // skeleton capacity (expansion follows the gameplay batch)

    explicit Party(std::uint64_t party_id);

    [[nodiscard]] std::uint64_t party_id() const noexcept;
    [[nodiscard]] std::uint64_t leader_player_id() const noexcept;
    [[nodiscard]] const std::vector<std::uint64_t>& members() const noexcept;
    [[nodiscard]] std::size_t member_count() const noexcept;
    [[nodiscard]] bool has_member(std::uint64_t player_id) const noexcept;
    [[nodiscard]] bool empty() const noexcept;

    bool add_member(std::uint64_t player_id);  // full/duplicate: reject; the first member leads
    bool leave(std::uint64_t player_id);       // leader leaving hands over to the earliest member
    bool kick(std::uint64_t target_player_id, std::uint64_t requester_player_id);
    bool transfer_leader(std::uint64_t new_leader_player_id);  // must be a member on the roster

private:
    std::uint64_t party_id_ = 0;
    std::uint64_t leader_player_id_ = 0;
    std::vector<std::uint64_t> members_;  // order-preserving (join order = handover order)
    std::unordered_map<std::uint64_t, std::size_t> member_index_;
};

// PartyManager: party_id is unique; an empty party (everyone left) is
// reclaimed immediately.
class PartyManager {
public:
    Party* create(std::uint64_t party_id, std::uint64_t leader_player_id);
    // only the leader may disband; reject when the party does not exist or
    // the requester is not the leader
    bool disband(std::uint64_t party_id, std::uint64_t requester_player_id);
    Party* find(std::uint64_t party_id) const noexcept;
    std::size_t party_count() const noexcept;

private:
    std::vector<std::unique_ptr<Party>> parties_;
    std::unordered_map<std::uint64_t, std::size_t> by_id_;
};

} // namespace apollo::game::social
