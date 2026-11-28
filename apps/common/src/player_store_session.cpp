#include "player_store/player_store.hpp"
#include "player_store/business_wire.hpp"
#include "player_store/migration_puller.hpp"
#include "player_store/migration_wire.hpp"
#include "player_store_detail.hpp"
#include "apollo/core/log/log_manager.h"
#include "apollo/game/base/avatar_reward_sink.hpp"
#include "apollo/protocol/messages.hpp"
#include "apollo/protocol/codec.hpp"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>

namespace player_store {

namespace {

// Library-side log outlet (single definition in detail; this unit forwards - defined in player_store.cpp)
apollo::core::log::Logger& blog() {
    return store_detail::blog();
}

} // namespace

std::shared_ptr<apollo::game::base::Avatar> PlayerStore::activatePlayer(PlayerID playerId) {
    // Save serialization: fresh check, seeding and dirty clearing share one critical section - concurrent activations must not double-seed
    std::lock_guard<std::mutex> lock(storeMutex_);
    PlayerData data;
    if (!database_->loadPlayer(playerId, data)) {
        return nullptr;
    }

    // Write-side generation ledger seeding (L64 Base half): on first profile load take the
    // profile generation (generations continue across restarts); with an existing entry take
    // the max and never regress (re-activation never lowers the generation)
    if (const auto gen = writeGens_.find(playerId); gen != writeGens_.end()) {
        gen->second = std::max(gen->second, data.writeGen);
    } else {
        writeGens_.emplace(playerId, data.writeGen);
    }

    // Long-term state seeding (real reward persistence): exp treats the Avatar as the
    // durable source of truth - a new anchor is seeded from the current profile and the
    // flush collection writes back with overwrite; seed only new anchors (adding to an
    // existing anchor again would double-count).
    const bool fresh = avatarManager_->find(playerId) == nullptr;
    auto avatar = activateAvatar(playerId);
    if (!avatar) {
        return nullptr;
    }
    if (fresh) {
        avatar->add_progress(apollo::game::base::AvatarRewardSink::kExpKey,
                             data.exp);
        // Home-zone load seeding (L118): the profile is the home-zone source of truth
        // (written back by flush), restoring the assignment on a new anchor; 0 = unassigned,
        // kept as-is (the migration takeover path lands it explicitly via adoptPlayer)
        if (data.homeZoneId != 0) {
            avatar->set_home_zone_id(data.homeZoneId);
        }
    }

    avatar->clear_dirty();
    return avatar;
}

void PlayerStore::set_directory_event_sink(
    apollo::game::session::PlayerDirectory::EventSink sink) {
    directoryEventSink_ = std::move(sink);
}

bool PlayerStore::bindSession(
    PlayerID playerId,
    const apollo::game::base::SessionBinding& binding
) {
    if (!avatarManager_->find(playerId)) {
        // Not yet activated, so activate first (activatePlayer holds its own serialization
        // point); the state check on the rejection path is re-evaluated inside the critical
        // section below - freezing may land in the window between find and the lock
        if (!activatePlayer(playerId)) {
            blog().warning("Player " + std::to_string(playerId)
                           + " bind rejected (no profile)");
            return false;
        }
    }

    // Frozen anchors reject binding (P3-6 late input): write authority has already been
    // handed to the new process (§9.2 (1)); a late rebind/reconnect must not flip
    // Transferring back to Online (otherwise the source domain regains write authority and
    // re-enters the roster set - a breach in the double-write invariant)
    std::lock_guard<std::mutex> lock(storeMutex_);
    auto avatar = avatarManager_->find(playerId);
    if (!avatar) {
        return false;
    }
    if (avatar->state() == apollo::game::base::AvatarState::Transferring) {
        blog().warning("Player " + std::to_string(playerId)
                       + " bind rejected (frozen for migration)");
        return false;
    }

    // Stale-session late input rejected (D07 §3.2): a lower-generation rebind within the
    // same session line means an older generation that outlived its session (a gateway
    // reconnect with bindGeneration +1 arriving late) - overwriting it would roll the
    // binding back to an invalid state, so reject. Adjudicate only within the same
    // session_id line: bindGeneration is a gateway per-session in-memory counter (reset
    // to 1 on restart), so across session_ids (a new session after restart / a fresh
    // login) it is a new line with a new generation and is accepted as usual - strict
    // cross-line monotonicity would wrongly kill normal re-logins. 0 = the old endpoint
    // never declared it (wire decode default for a missing field), accepted as-is without
    // inference.
    const auto& current = avatar->session_binding();
    if (binding.session_id == current.session_id
        && binding.session_version != 0 && current.session_version != 0
        && binding.session_version < current.session_version) {
        blog().warning("Player " + std::to_string(playerId)
                       + " bind rejected (stale session version "
                       + std::to_string(binding.session_version) + " < bound "
                       + std::to_string(current.session_version) + ")");
        return false;
    }

    avatar->bind_session(binding);
    avatar->set_state(apollo::game::base::AvatarState::Online);
    sessionLocator_->bind(playerId, binding);

    // Directory event source (1) (P1-2): session establishment reports a same-shaped
    // SessionUp event (the authoritative directory lives in the manager domain; an absent
    // sink stays silent, cross-process bus reporting comes with P3)
    if (directoryEventSink_) {
        apollo::game::session::PlayerDirectory::Event event;
        event.kind = apollo::game::session::PlayerDirectory::Event::Kind::SessionUp;
        event.player_id = playerId;
        event.binding = binding;
        if (avatar->world_assignment().is_assigned()) {
            event.assignment = avatar->world_assignment();
        }
        directoryEventSink_(event);
    }
    return true;
}

bool PlayerStore::unbindSession(protocol::SessionID sessionId) {
    const auto playerId = sessionLocator_->find_player_by_session(sessionId);
    if (!playerId.has_value()) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(storeMutex_);
        if (auto avatar = avatarManager_->find(*playerId)) {
            avatar->unbind_session(sessionId);
            avatar->set_state(apollo::game::base::AvatarState::Disconnected);
        }
    }

    sessionLocator_->unbind_session(sessionId);

    // Directory event source (1) (P1-2): session teardown reports a same-shaped SessionDown event
    if (directoryEventSink_) {
        apollo::game::session::PlayerDirectory::Event event;
        event.kind = apollo::game::session::PlayerDirectory::Event::Kind::SessionDown;
        event.player_id = *playerId;
        event.reason = apollo::game::session::PlayerDirectory::kReasonLogout;
        directoryEventSink_(event);
    }
    return true;
}

std::shared_ptr<apollo::game::base::Avatar> PlayerStore::findAvatar(PlayerID playerId) const {
    return avatarManager_->find(playerId);
}

std::optional<PlayerID> PlayerStore::findPlayerBySession(protocol::SessionID sessionId) const {
    return sessionLocator_->find_player_by_session(sessionId);
}

std::vector<apollo::game::session::MirrorEntry> collect_mirror_entries(
    const PlayerStore& store, std::uint32_t hosting_zone) {
    std::vector<apollo::game::session::MirrorEntry> sessions;
    const auto avatars = store.avatar_manager();
    if (!avatars) {
        return sessions;
    }
    // See the header comment (collect_mirror_entries) for the hosting-domain contract and the frozen-anchor filtering semantics.
    sessions.reserve(avatars->avatar_count());
    for (const auto& avatar : avatars->snapshot()) {
        if (!avatar || avatar->player_id() == 0) {
            continue;
        }
        if (avatar->state() ==
            apollo::game::base::AvatarState::Transferring) {
            continue;
        }
        apollo::game::session::MirrorEntry e;
        e.player_id = avatar->player_id();
        e.session_id = avatar->session_binding().session_id;
        e.gateway_id = avatar->session_binding().gateway_id;
        e.zone_id = hosting_zone;
        e.state = apollo::game::session::PlayerDirectory::EntryState::Online;
        e.assignment = avatar->world_assignment();
        sessions.push_back(e);
    }
    return sessions;
}

} // namespace player_store

