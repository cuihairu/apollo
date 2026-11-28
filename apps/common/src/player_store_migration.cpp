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

// ---- Player migration acceptance surface (P0-2 route 2 step 1, the zone side of the backup-revive §9.2 five steps) ----

bool PlayerStore::freezePlayer(PlayerID playerId) {
    {
        std::lock_guard<std::mutex> lock(storeMutex_);
        const auto avatar = avatarManager_->find(playerId);
        if (!avatar) {
            return false;
        }
        // Read-only state first (§9.2 (1)): enter Transferring before appending segments -
        // autoSave/RPC saves and journal drain gate on the read-only state (three guards:
        // flushDirtyAvatars, handleDbSaveRequest, drainJournal sink); after this, no new
        // queue tasks are created for this player
        avatar->set_state(apollo::game::base::AvatarState::Transferring);
    }
    // Drain in-flight work (write-order close-out): only after all this player's queued
    // tasks have landed may the freeze-segment synchronous direct write be the final
    // writer - otherwise an in-flight old snapshot landing after the freeze write means
    // old overwrites new. Wait without the lock (worker finalize needs storeMutex_, so
    // spinning inside the lock deadlocks); sleep in slices (a bare spin flakes on macOS CI)
    while (saveQueue_->has_pending_or_inflight(playerId)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    {
        std::lock_guard<std::mutex> lock(storeMutex_);
        const auto avatar = avatarManager_->find(playerId);
        if (!avatar) {
            return false;
        }
        // Level the journal segment (write-ahead already appended -> a synchronous direct
        // write catches up the profile: millisecond-scale on the low-frequency migration
        // surface - after this the player is read-only and no double write occurs)
        if (avatar->needs_save()) {
            PlayerData data;
            if (database_->loadPlayer(playerId, data)) {
                // Freeze-segment synchronous leveling: unflushed reward deltas are saved
                // with the freeze (only then does the snapshot carry the latest exp - no
                // reward is lost in migration); the synchronous direct write is the save,
                // and its journal sequence is recorded directly in the watermark (replay
                // by drain consumes the same segment without rewriting it)
                data.exp = avatar->progress(
                    apollo::game::base::AvatarRewardSink::kExpKey);
                // The settled ring lives in the same durable unit as exp (L132): freeze
                // leveling writes back the anchor's ring as well - if leveling wrote exp
                // but not the ring, a profile carried out by the snapshot would contain the
                // new settlement while the ring lacked the entry, so cross-domain replay
                // would double-credit (a missing ring means replay treats it as a new entry)
                data.settledIds.assign(avatar->settled_ids().begin(),
                                       avatar->settled_ids().end());
                // The write side keeps its own generation (L64 Base half; the database half
                // checks monotonicity) - the baseline is the current profile, the source of
                // truth for seeding a missing entry
                data.writeGen = nextWriteGen(playerId, &data.writeGen);
                const auto seq = appendJournal(data);
                const bool saved = database_->savePlayer(data);
                if (!saved) {
                    refundWriteGen(playerId, data.writeGen);  // Rejection does not burn a generation (L120)
                }
                if (saved && seq != 0) {
                    auto& landed = landedSeqs_[playerId];
                    if (seq > landed) {
                        landed = seq;
                    }
                }
                avatar->clear_dirty();
            }
        }
    }
    blog().info("Player " + std::to_string(playerId) + " frozen for migration");
    return true;
}

PlayerStore::PlayerSnapshotData PlayerStore::snapshotPlayer(PlayerID playerId) {
    PlayerSnapshotData out;
    // Serialization plus the precondition means frozen (Transferring) - reject if not
    // frozen (prevents a snapshot of a half-written state, §9.2 order (1)->(2)); once the
    // freeze drain completes the profile is final, and reads under the lock see no
    // concurrent writes
    std::lock_guard<std::mutex> lock(storeMutex_);
    auto avatar = avatarManager_->find(playerId);
    if (!avatar
        || avatar->state() != apollo::game::base::AvatarState::Transferring) {
        out.error_message = "player not frozen";
        return out;
    }
    PlayerData data;
    if (!database_->loadPlayer(playerId, data)) {
        out.error_message = "no profile";
        return out;
    }
    out.success = true;
    out.profile_json = data.toJson();
    const auto& binding = avatar->session_binding();
    out.session_id = binding.session_id;
    out.gateway_id = binding.gateway_id;
    out.home_zone_id = avatar->home_zone_id();
    return out;
}

void PlayerStore::storeMigrationSnapshot(PlayerID playerId, PlayerSnapshotData snapshot) {
    std::lock_guard<std::mutex> lock(storeMutex_);
    migrationSnapshots_[playerId] = std::move(snapshot);
}

bool PlayerStore::adoptPlayer(PlayerID playerId, const std::string& profileJson,
                             std::uint64_t sessionId, std::uint32_t gatewayId,
                             std::uint32_t homeZoneId) {
    PlayerData data;
    if (!profileJson.empty()) {
        data = PlayerData::fromJson(profileJson);
    }
    data.playerId = playerId;  // Explicit parameters are authoritative (defensive against payload drift)

    {
        std::lock_guard<std::mutex> lock(storeMutex_);
        // Takeover save watermark: earlier journal entries all belong to the old domain - on replay they are consumed without saving
        adoptWatermarks_[playerId] = (journal_ ? journal_->next_sequence() : 0);
        // Takeover seeding converges (real reward persistence): the profile (snapshot) is
        // authoritative for this domain's exp - normalize the anchor to the profile's
        // current value (when an existing anchor holds startup-seeded or stale values,
        // converge by the difference, never add replay on top).
        auto avatar = avatarManager_->activate(playerId);
        if (!avatar) {
            return false;
        }
        avatar->add_progress(
            apollo::game::base::AvatarRewardSink::kExpKey,
            data.exp - avatar->progress(apollo::game::base::AvatarRewardSink::kExpKey));
        apollo::game::base::SessionBinding binding;
        binding.session_id = sessionId;
        binding.gateway_id = gatewayId;
        avatar->bind_session(binding);
        avatar->set_home_zone_id(homeZoneId);
        // The settled ring is taken over with the profile (L132 settlement idempotency):
        // the snapshot JSON carries the source domain's ring - once the target domain's
        // anchor is seeded, a lost-receipt replay in the new domain also hits the ring and
        // does not double-credit
        avatar->restore_settled(data.settledIds);
        // Temporary read-only gate: Transferring blocks new flush/RPC/drain tasks for the
        // player; after in-flight tasks drain, this domain writes the profile directly
        // (final value = snapshot) with no late overwrite by an old snapshot
        avatar->set_state(apollo::game::base::AvatarState::Transferring);
    }
    // Drain in-flight work (write-order close-out, same as freezePlayer; slice-sleep without the lock)
    while (saveQueue_->has_pending_or_inflight(playerId)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    {
        std::lock_guard<std::mutex> lock(storeMutex_);
        const auto avatar = avatarManager_->find(playerId);
        if (!avatar) {
            return false;
        }
        // The write side keeps its own generation (L64 Base half): the takeover snapshot
        // is the seeding source of truth, stamped and then saved - the database floor
        // advances with takeover, so late writes from the old process are always rejected
        data.writeGen = nextWriteGen(playerId, &data.writeGen);
        if (!database_->savePlayer(data)) {
            refundWriteGen(playerId, data.writeGen);  // Rejection does not burn a generation (L120)
            avatar->set_state(apollo::game::base::AvatarState::Offline);
            return false;
        }
        avatar->clear_dirty();  // Profile written directly to disk - not dirty (autoSave no longer touches it)
        avatar->set_state(apollo::game::base::AvatarState::Online);
    }
    blog().info("Player " + std::to_string(playerId)
                + " adopted with write authority");
    return true;
}

// Migration-family handlers (933/935/937): wire surface = full migration_wire frames;
// a decode failure returns an ErrorMessage (same error-reply convention as Unknown message type).

std::vector<uint8_t> PlayerStore::handlePlayerFreezeRequest(
    const std::vector<uint8_t>& request) {
    protocol::SessionID session = 0;
    migration::FreezeRequest req;
    if (!migration::decodeFrame(request, req, session)) {
        protocol::ErrorMessage err;
        err.code = static_cast<uint32_t>(protocol::MessageType::ERROR);
        err.message = "Bad player freeze request";
        return protocol::MessageCodec::encode(
            err, protocol::MessageCodec::parseHeader(request).sessionId);
    }
    const bool accepted = freezePlayer(req.player_id);
    migration::FreezeReply reply;
    reply.player_id = req.player_id;
    reply.request_id = req.request_id;
    reply.accepted = accepted;
    if (!accepted) {
        reply.error_message = "unknown player or no avatar";
    }
    return migration::encodeFrame(reply, session);
}

// Settlement score crediting acceptance (958): the Base business acceptance surface
// after profile ownership switches - World settlement posts credits via a returned
// business request, with no cross-boundary anchor pointer. Idempotency/replay dedup
// belongs to the caller's ledger (the World-side SettlementLedger); no anchor here or an
// anchor in Transferring -> accepted=0 (the caller keeps the entry pending). Posting
// follows AvatarRewardSink semantics (exp key plus mark_dirty, saved via SaveQueue).

std::vector<uint8_t> PlayerStore::handlePlayerScoreCreditRequest(
    const std::vector<uint8_t>& request) {
    protocol::SessionID session = 0;
    business::ScoreCreditRequest req;
    if (!business::decodeFrame(request, req, session)) {
        protocol::ErrorMessage err;
        err.code = static_cast<uint32_t>(protocol::MessageType::ERROR);
        err.message = "Bad player score credit request";
        return protocol::MessageCodec::encode(
            err, protocol::MessageCodec::parseHeader(request).sessionId);
    }
    // D19 compatibility with unupgraded clients: the reply mirrors the request's frame
    // shape - a legacy-shaped request (no settlement_id trailing field) gets a legacy reply
    // (the old client's strict full-frame decode passes); a new-shaped request gets the
    // full-field reply. Decide by frame shape, not by value (a new-shaped request with an
    // explicit settlement_id=0 still gets all fields).
    const bool legacy_shape = business::score_credit_request_legacy_shape(request);
    business::ScoreCreditReply reply;
    reply.player_id = req.player_id;
    reply.request_id = req.request_id;
    reply.settlement_id = req.settlement_id;
    const auto avatar = findAvatar(req.player_id);
    if (!avatar) {
        reply.error_message = "unknown player or no avatar";
    } else if (avatar->state() ==
               apollo::game::base::AvatarState::Transferring) {
        reply.error_message = "avatar transferring";
    } else if (req.settlement_id != 0 &&
               avatar->was_settled(req.settlement_id)) {
        // L132 settlement idempotency: this settlement ID was already accepted (replay
        // after a lost receipt or a post-crash profile reload) - accept but do not
        // double-credit (idempotent reply). The score follows the ledger's resubmission and
        // is not posted again. Legacy-shaped requests with settlement_id=0 follow the old
        // contract of not recording replays (was_settled(0) is always false, so each legacy
        // credit is posted as-is).
        reply.accepted = true;
        reply.duplicate = true;
    } else {
        apollo::game::base::AvatarRewardSink sink(*avatar);
        sink.on_reward(req.player_id, req.score);
        // Record the name in the settled ring (same durable unit as the exp entry;
        // mark_dirty saves it with SaveQueue - there is no state where exp was written but
        // the ring was not, so a retry hitting the ring does not double-credit)
        avatar->mark_settled(req.settlement_id, req.score);
        reply.accepted = true;
    }
    return legacy_shape ? business::encodeFrameLegacy(reply, session)
                        : business::encodeFrame(reply, session);
}

std::vector<uint8_t> PlayerStore::handlePlayerSnapshotRequest(
    const std::vector<uint8_t>& request) {
    protocol::SessionID session = 0;
    migration::SnapshotRequest req;
    if (!migration::decodeFrame(request, req, session)) {
        protocol::ErrorMessage err;
        err.code = static_cast<uint32_t>(protocol::MessageType::ERROR);
        err.message = "Bad player snapshot request";
        return protocol::MessageCodec::encode(
            err, protocol::MessageCodec::parseHeader(request).sessionId);
    }
    const auto snap = snapshotPlayer(req.player_id);
    migration::SnapshotReply reply;
    reply.player_id = req.player_id;
    reply.request_id = req.request_id;
    reply.success = snap.success;
    reply.error_message = snap.error_message;
    reply.profile_json = snap.profile_json;
    reply.session_id = snap.session_id;
    reply.gateway_id = snap.gateway_id;
    reply.home_zone_id = snap.home_zone_id;
    return migration::encodeFrame(reply, session);
}

std::vector<uint8_t> PlayerStore::handlePlayerHandoffRequest(
    const std::vector<uint8_t>& request) {
    protocol::SessionID session = 0;
    migration::HandoffRequest req;
    if (!migration::decodeFrame(request, req, session)) {
        protocol::ErrorMessage err;
        err.code = static_cast<uint32_t>(protocol::MessageType::ERROR);
        err.message = "Bad player handoff request";
        return protocol::MessageCodec::encode(
            err, protocol::MessageCodec::parseHeader(request).sessionId);
    }
    // Reject duplicate takeover (P3-6 authoritative-generation high-water mark):
    // new_epoch <= the generation already adopted here means a stale 937 replay or late
    // handoff, rejected before any pull - no re-pulling of the old profile and no second
    // adopt (which would overwrite post-migration writes on the target side). See the
    // adoptedEpochs_ member comment.
    {
        std::lock_guard<std::mutex> lock(storeMutex_);
        const auto adopted = adoptedEpochs_.find(req.player_id);
        if (adopted != adoptedEpochs_.end() &&
            req.new_epoch <= adopted->second) {
            migration::HandoffReply dup;
            dup.player_id = req.player_id;
            dup.request_id = req.request_id;
            dup.error_message =
                "duplicate takeover: epoch " + std::to_string(req.new_epoch)
                + " <= adopted " + std::to_string(adopted->second);
            blog().warning("Player " + std::to_string(req.player_id)
                           + " handoff rejected (" + dup.error_message + ")");
            return migration::encodeFrame(dup, session);
        }
    }
    // Snapshot-in-place precondition (step 2'): no staged snapshot and 937 carries a
    // source address -> pull on the spot (five-step stage 2: the new zone dials 935 on the
    // old zone, which has already flushed before sending; synchronous and millisecond-scale
    // on this low-frequency migration surface, batch async work is deferred to a later
    // batch). Empty source and no staged snapshot -> reject (stage 2 -> 3 cannot be skipped).
    auto it = migrationSnapshots_.find(req.player_id);
    migration::HandoffReply reply;
    reply.player_id = req.player_id;
    reply.request_id = req.request_id;
    if (it == migrationSnapshots_.end() && !req.source_host.empty()
            && req.source_port != 0) {
        if (config_.m1RouteJson.empty()) {
            reply.error_message = "no route table for migration pull";
            return migration::encodeFrame(reply, session);
        }
        migration::MigrationPuller puller(config_.m1RouteJson, req.source_host,
                                          static_cast<std::uint16_t>(req.source_port));
        if (!puller.ready() || !puller.waitUp()) {
            reply.error_message = "migration pull: source unreachable";
            return migration::encodeFrame(reply, session);
        }
        auto pulled = puller.pull(req.player_id, req.request_id);
        puller.shutdown();
        if (!pulled.success) {
            reply.error_message = "migration pull failed: " + pulled.error_message;
            return migration::encodeFrame(reply, session);
        }
        storeMigrationSnapshot(req.player_id, std::move(pulled));
        it = migrationSnapshots_.find(req.player_id);
    }
    if (it == migrationSnapshots_.end()) {
        reply.error_message = "no migration snapshot stored";
        return migration::encodeFrame(reply, session);
    }
    std::string profile;
    std::uint32_t homeZone = 0;
    {
        std::lock_guard<std::mutex> lock(storeMutex_);
        profile = it->second.profile_json;
        homeZone = it->second.home_zone_id;
        migrationSnapshots_.erase(it);
    }
    reply.accepted = adoptPlayer(req.player_id, profile, req.session_id,
                                 req.gateway_id, homeZone);
    if (!reply.accepted) {
        reply.error_message = "adopt failed";
    } else {
        std::lock_guard<std::mutex> lock(storeMutex_);
        adoptedEpochs_[req.player_id] = req.new_epoch;  // Authoritative generation posted to the books (§9.2 (3))
    }
    blog().info("Player " + std::to_string(req.player_id) + " handoff accepted (new epoch="
                + std::to_string(req.new_epoch) + ")");
    return migration::encodeFrame(reply, session);
}

} // namespace player_store

