#pragma once

#include "apollo/game/world/world_session.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace apollo::game::world {

class WorldSessionManager {
public:
    using SessionPtr = std::shared_ptr<WorldSession>;

    SessionPtr create_session(WorldSession::SessionId session_id, WorldSession::PlayerId player_id);
    SessionPtr find_session(WorldSession::SessionId session_id) const;
    SessionPtr find_by_player(WorldSession::PlayerId player_id) const;
    SessionPtr suspend_session(WorldSession::SessionId session_id);
    SessionPtr resume_session(WorldSession::SessionId session_id);
    SessionPtr transfer_session(WorldSession::SessionId session_id,
                                std::uint32_t target_world_id,
                                Instance::InstanceId target_map_instance_id,
                                std::uint64_t target_space_id,
                                bool inbound = false);
    SessionPtr complete_transfer(WorldSession::SessionId session_id);
    // Disconnect occurs mid-transfer (P1-1): TransferringOut/In -> Suspended
    // suspension window, with pending kept (resolved by complete/abort after
    // reconnect); non-mid-transfer states return nullptr
    SessionPtr suspend_transfer_session(WorldSession::SessionId session_id);
    // Failure rollback branch (P0-4): if the target is unreachable or the peer
    // refuses, clear pending and return to the pre-transfer state;
    // non-mid-transfer states (including plain suspension without pending)
    // return nullptr
    SessionPtr abort_transfer(WorldSession::SessionId session_id);
    // Close flow fix (P0-4): close_session only sets Leaving (the session
    // remains resident and findable, an observable window);
    // finalize_session verifies Leaving, then sets Closed and removes the index entry
    SessionPtr close_session(WorldSession::SessionId session_id);
    SessionPtr finalize_session(WorldSession::SessionId session_id);

    // ---- Disconnect suspension window (P1-6, lifecycle section 2.4) ----
    // Windowed suspension: resume_token and the window share one TTL
    // (deadline = now + window)
    SessionPtr suspend_session(WorldSession::SessionId session_id, std::uint64_t now_tick,
                               std::uint64_t window_ticks, std::uint64_t resume_token);
    // Resume within the window: double-key (session_id, token) validation +
    // not expired
    SessionPtr resume_session(WorldSession::SessionId session_id, std::uint64_t resume_token,
                              std::uint64_t now_tick);
    // sweep: terminate Suspended sessions whose window has expired
    // (close -> finalize -> index removal); returns the terminated session_ids
    // (callers use them to remove the Avatars from scenes)
    std::vector<WorldSession::SessionId> sweep_suspended(std::uint64_t now_tick);

    [[nodiscard]] std::size_t session_count() const;

private:
    // Same-player takeover (D10 case 4, sole writer of player data): evict the
    // old session before the new one lands in the table. The caller must hold
    // mutex_ (called only from create_session).
    void evict_superseded_session(WorldSession::SessionId old_session_id);

    mutable std::mutex mutex_;
    std::unordered_map<WorldSession::SessionId, SessionPtr> sessions_;
    // Player index keyed by the strongly typed PlayerId (P0-2): the index
    // semantics are explicitly "find a session by player identity", cleanly
    // separated at the type level from lookup by entity (EntityId)
    std::unordered_map<apollo::game::core::PlayerId, WorldSession::SessionId,
                       apollo::game::core::PlayerIdHash>
        player_index_;
};

} // namespace apollo::game::world
