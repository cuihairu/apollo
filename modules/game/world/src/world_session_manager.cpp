#include "apollo/game/world/world_session_manager.hpp"

namespace apollo::game::world {

WorldSessionManager::SessionPtr WorldSessionManager::create_session(
    WorldSession::SessionId session_id,
    WorldSession::PlayerId player_id) {
    std::lock_guard<std::mutex> lock(mutex_);

    // Same-player takeover (D10 case 4, sole writer of player data): before the
    // new session id lands in the table, evict the old session it displaces.
    // From then on find_session returns null for the old id, so its late
    // simulated inputs/settlement no longer resolve to the player ("after the
    // old session is evicted, only the new session may write").
    if (const auto it = player_index_.find(player_id);
        it != player_index_.end() && it->second != session_id) {
        evict_superseded_session(it->second);
    }

    // Session id reuse (gateway restart: the base address re-sends an old id):
    // the same id already belongs to another player — evict the old row rather
    // than silently overwriting it (cross-player id mixups break the twin
    // invariants "one row per id / one row per player"). Reuse the existing
    // takeover helper: the old session is driven to a terminal state and its
    // player index entry removed, after which this id can safely take over.
    if (const auto it = sessions_.find(session_id);
        it != sessions_.end() && it->second->player_id() != player_id) {
        evict_superseded_session(session_id);
    }

    // Re-entry with the same id and player (the old id is still in the table
    // after a takeover, or the caller declares it twice): return the existing
    // row idempotently — do not create or overwrite (so a caller holding the
    // old object cannot drift apart from the new row). Write back the index as
    // well, to keep future takeover paths from drifting into a state where the
    // id is in the table but the player index is stale.
    if (const auto it = sessions_.find(session_id); it != sessions_.end()) {
        player_index_[player_id] = session_id;
        return it->second;
    }

    auto session = std::make_shared<WorldSession>(session_id, player_id);
    sessions_[session_id] = session;
    player_index_[player_id] = session_id;
    return session;
}

void WorldSessionManager::evict_superseded_session(WorldSession::SessionId old_session_id) {
    const auto it = sessions_.find(old_session_id);
    if (it == sessions_.end()) {
        return;
    }
    const auto session = it->second;
    // Takeover eviction: unconditionally drive the old session to a terminal
    // state and remove its index entry (set_state is a public surface; a
    // terminal state rejects every transition method, so a caller holding the
    // shared_ptr can tell it was evicted by observing Closed).
    session->set_state(WorldSessionState::Closed);
    sessions_.erase(it);
    // Remove the player index entry only while it still points at the old
    // session — a new session may have taken over, and its entry must not be
    // deleted by mistake.
    if (const auto pi = player_index_.find(session->player_id());
        pi != player_index_.end() && pi->second == old_session_id) {
        player_index_.erase(pi);
    }
}

WorldSessionManager::SessionPtr WorldSessionManager::find_session(WorldSession::SessionId session_id) const {
    std::lock_guard<std::mutex> lock(mutex_);

    const auto it = sessions_.find(session_id);
    return it == sessions_.end() ? nullptr : it->second;
}

WorldSessionManager::SessionPtr WorldSessionManager::find_by_player(WorldSession::PlayerId player_id) const {
    std::lock_guard<std::mutex> lock(mutex_);

    const auto player_it = player_index_.find(player_id);
    if (player_it == player_index_.end()) {
        return nullptr;
    }

    const auto session_it = sessions_.find(player_it->second);
    return session_it == sessions_.end() ? nullptr : session_it->second;
}

WorldSessionManager::SessionPtr WorldSessionManager::suspend_session(WorldSession::SessionId session_id) {
    std::lock_guard<std::mutex> lock(mutex_);

    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return nullptr;
    }

    // State check (P0-4): a non-Active session cannot be suspended (returns
    // nullptr; state unchanged)
    if (!it->second->suspend()) {
        return nullptr;
    }
    return it->second;
}

WorldSessionManager::SessionPtr WorldSessionManager::suspend_session(
    WorldSession::SessionId session_id, std::uint64_t now_tick, std::uint64_t window_ticks,
    std::uint64_t resume_token) {
    std::lock_guard<std::mutex> lock(mutex_);

    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return nullptr;
    }
    if (!it->second->suspend_window(now_tick, window_ticks, resume_token)) {
        return nullptr;
    }
    return it->second;
}

WorldSessionManager::SessionPtr WorldSessionManager::resume_session(
    WorldSession::SessionId session_id, std::uint64_t resume_token, std::uint64_t now_tick) {
    std::lock_guard<std::mutex> lock(mutex_);

    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return nullptr;
    }
    if (!it->second->resume(resume_token, now_tick)) {
        return nullptr;
    }
    return it->second;
}

std::vector<WorldSession::SessionId> WorldSessionManager::sweep_suspended(
    std::uint64_t now_tick) {
    std::vector<WorldSession::SessionId> expired;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& [session_id, session] : sessions_) {
            if (session && session->state() == WorldSessionState::Suspended &&
                session->resume_window_expired(now_tick)) {
                expired.push_back(session_id);
            }
        }
    }

    // Window expiry terminates via the P0-4 close-out chain:
    // close (Leaving) -> finalize (Closed + index entry removed)
    std::vector<WorldSession::SessionId> swept;
    swept.reserve(expired.size());
    for (const auto session_id : expired) {
        if (close_session(session_id) && finalize_session(session_id)) {
            swept.push_back(session_id);
        }
    }
    return swept;
}

WorldSessionManager::SessionPtr WorldSessionManager::resume_session(WorldSession::SessionId session_id) {
    std::lock_guard<std::mutex> lock(mutex_);

    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return nullptr;
    }

    // State check (P0-4): Suspended resumes / Entering activates — a
    // Closed/Leaving session cannot be resumed directly
    if (!it->second->resume()) {
        return nullptr;
    }
    return it->second;
}

WorldSessionManager::SessionPtr WorldSessionManager::transfer_session(
    WorldSession::SessionId session_id,
    std::uint32_t target_world_id,
    Instance::InstanceId target_map_instance_id,
    std::uint64_t target_space_id,
    bool inbound
) {
    std::lock_guard<std::mutex> lock(mutex_);

    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return nullptr;
    }

    // State check (P0-4): admission = Active; after the transfer begins the
    // session enters an observable Transferring window (no longer transient
    // until complete/abort), during which the route version advances.
    if (!it->second->begin_transfer(target_world_id, target_map_instance_id, target_space_id, inbound)) {
        return nullptr;
    }
    it->second->set_route_version(it->second->route_version() + 1);
    return it->second;
}

WorldSessionManager::SessionPtr WorldSessionManager::complete_transfer(WorldSession::SessionId session_id) {
    std::lock_guard<std::mutex> lock(mutex_);

    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return nullptr;
    }

    // State check (P0-4): only a session mid-transfer can be confirmed
    if (!it->second->complete_transfer()) {
        return nullptr;
    }
    return it->second;
}

WorldSessionManager::SessionPtr WorldSessionManager::suspend_transfer_session(
    WorldSession::SessionId session_id) {
    std::lock_guard<std::mutex> lock(mutex_);

    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return nullptr;
    }

    // Disconnect mid-transfer (P1-1, lifecycle §2.3 gap 4): enter the
    // suspension window instead of vanishing instantly
    if (!it->second->suspend_from_transfer()) {
        return nullptr;
    }
    return it->second;
}

WorldSessionManager::SessionPtr WorldSessionManager::abort_transfer(WorldSession::SessionId session_id) {
    std::lock_guard<std::mutex> lock(mutex_);

    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return nullptr;
    }

    // Failure rollback branch (P0-4): if the target is unreachable or the peer
    // refuses, clear the pending state and return to the pre-transfer state
    if (!it->second->abort_transfer()) {
        return nullptr;
    }
    return it->second;
}

WorldSessionManager::SessionPtr WorldSessionManager::close_session(WorldSession::SessionId session_id) {
    std::lock_guard<std::mutex> lock(mutex_);

    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return nullptr;
    }

    // Close flow fix (P0-4, lifecycle §2 audit): after transitioning to
    // Leaving the session remains resident and findable (an observable
    // window), terminated explicitly by finalize_session; it is no longer
    // swallowed straight into Closed in one step.
    if (!it->second->begin_leave()) {
        return nullptr;  // already Leaving/Closed
    }
    return it->second;
}

WorldSessionManager::SessionPtr WorldSessionManager::finalize_session(WorldSession::SessionId session_id) {
    std::lock_guard<std::mutex> lock(mutex_);

    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return nullptr;
    }

    // Terminal check (P0-4): only Leaving may transition into Closed (terminal)
    if (it->second->state() != WorldSessionState::Leaving) {
        return nullptr;
    }

    it->second->set_state(WorldSessionState::Closed);
    auto session = it->second;
    player_index_.erase(session->player_id());
    sessions_.erase(it);
    return session;
}

std::size_t WorldSessionManager::session_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sessions_.size();
}

} // namespace apollo::game::world
