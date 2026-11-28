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

const char* toAvatarStateString(apollo::game::base::AvatarState state) {
    using apollo::game::base::AvatarState;

    switch (state) {
        case AvatarState::Loading:
            return "loading";
        case AvatarState::Online:
            return "online";
        case AvatarState::Transferring:
            return "transferring";
        case AvatarState::Disconnected:
            return "disconnected";
        case AvatarState::Saving:
            return "saving";
        case AvatarState::Offline:
            return "offline";
        default:
            return "unknown";
    }
}

} // namespace

std::vector<uint8_t> PlayerStore::dispatchRequest(const std::vector<uint8_t>& data) {
    // Maintenance gate (G-3, §10.2-(1)): no new requests are accepted while shutting
    // down - the acceptance surface uniformly replies with the under-maintenance response
    // (an error reply in the same family as Unknown message type; the stub transport tree
    // has no control channel surface, so the maintenance semantics live at the acceptance
    // entry)
    if (shuttingDown_) {
        protocol::ErrorMessage err;
        err.code = static_cast<uint32_t>(protocol::MessageType::ERROR);
        err.message = "Server is shutting down";
        return protocol::MessageCodec::encode(
            err, protocol::MessageCodec::parseHeader(data).sessionId);
    }

    auto header = protocol::MessageCodec::parseHeader(data);
    auto msgType = static_cast<protocol::MessageType>(header.type);

    // L69 acceptance-surface compatibility floor: malformed or legacy-shaped message
    // bodies under a valid frame header (truncated JSON, payload from an unupgraded
    // client) get a structured ERROR reply (session id preserved) and never throw an
    // exception at the pump thread.
    try {
    switch (msgType) {
        case protocol::MessageType::DB_LOAD_REQUEST:
            return handleDbLoadRequest(data);

        case protocol::MessageType::DB_SAVE_REQUEST:
            return handleDbSaveRequest(data);

        case protocol::MessageType::DB_QUERY_REQUEST:
            return handleDbQueryRequest(data);

        case protocol::MessageType::PLAYER_ACTIVATE_REQUEST:
            return handlePlayerActivateRequest(data);

        case protocol::MessageType::PLAYER_BIND_SESSION_REQUEST:
            return handlePlayerBindSessionRequest(data);

        // Player migration family (P0-2 route 2; 933/935 accepted by the old zone, 937
        // accepted by the new zone - orchestration decides which role this one acceptance
        // surface plays. TYPE pins the generated MsgId (the legacy enum has no internal
        // family); the case labels cast back to the enum)
        case static_cast<protocol::MessageType>(migration::FreezeRequest::TYPE):
            return handlePlayerFreezeRequest(data);

        case static_cast<protocol::MessageType>(migration::SnapshotRequest::TYPE):
            return handlePlayerSnapshotRequest(data);

        case static_cast<protocol::MessageType>(migration::HandoffRequest::TYPE):
            return handlePlayerHandoffRequest(data);

        // Settlement score crediting (P1 core business and settlement migration; 958 - the
        // business request returned by World settlement, anchor write authority lives in
        // this store)
        case static_cast<protocol::MessageType>(business::ScoreCreditRequest::TYPE):
            return handlePlayerScoreCreditRequest(data);

        // PLAYER_ASSIGN_WORLD_REQUEST / PLAYER_RESOLVE_ROUTE_REQUEST
        // belong to the baseappmgr domain (directory plus placement adjudication); base no
        // longer accepts them.

        case protocol::MessageType::PING:
            return handlePing(data);

        default:
            protocol::ErrorMessage err;
            err.code = static_cast<uint32_t>(protocol::MessageType::ERROR);
            err.message = "Unknown message type";
            return protocol::MessageCodec::encode(err, header.sessionId);
    }
    } catch (const std::exception&) {
        protocol::ErrorMessage err;
        err.code = static_cast<uint32_t>(protocol::MessageType::ERROR);
        err.message = "Malformed request body";
        return protocol::MessageCodec::encode(err, header.sessionId);
    }
}

std::vector<uint8_t> PlayerStore::handleDbLoadRequest(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());

    auto loadReq = protocol::MessageCodec::decodeBody<protocol::DbLoadRequest>(bodyData);

    protocol::DbLoadResponse response;
    response.success = false;

    PlayerData data;
    if (database_->loadPlayer(loadReq.playerId, data)) {
        auto avatar = activatePlayer(loadReq.playerId);
        response.success = true;
        response.jsonData = data.toJson();

        blog().info("Loaded player " + std::to_string(loadReq.playerId) + " data");
    } else {
        response.errorMessage = "Player not found";
    }

    return protocol::MessageCodec::encode(response, header.sessionId);
}

std::vector<uint8_t> PlayerStore::handleDbSaveRequest(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());

    auto saveReq = protocol::MessageCodec::decodeBody<protocol::DbSaveRequest>(bodyData);

    protocol::DbSaveResponse response;
    response.success = false;

    // Save serialization: state checks, the exp contract, journal append and enqueue all
    // share one critical section - interleaving atomically with the auto-save flush enqueue
    // point, so a player's task order is sequenced inside its SaveQueue slot
    bool accepted = false;
    bool frozen = false;
    {
        std::lock_guard<std::mutex> lock(storeMutex_);
        // Frozen anchors reject saves (P3-6 late input): the migration read-only state
        // neither appends to the journal/queue nor sets Saving - the old path flipped the
        // write state here (overwriting Transferring) and appended, in direct conflict with
        // the double-write invariant (§9.2 (1))
        const auto avatar = avatarManager_->find(saveReq.playerId);
        if (avatar &&
            avatar->state() == apollo::game::base::AvatarState::Transferring) {
            frozen = true;
        } else {
            // Asynchronous save
            SaveTask task;
            task.playerId = saveReq.playerId;
            task.data = PlayerData::fromJson(saveReq.jsonData);
            // exp defers to the anchor's long-term state (real reward persistence
            // contract): the payload's exp may be a stale snapshot replay - the anchor is
            // the source of truth, and overwriting prevents an old value from rolling back.
            // Same contract for the home zone (L118): the payload's homeZoneId may be a
            // stale-domain replay, and the anchor's current value overrides it
            if (avatar) {
                task.data.exp = avatar->progress(
                    apollo::game::base::AvatarRewardSink::kExpKey);
                task.data.homeZoneId = avatar->home_zone_id();
            }
            if (database_->ownsJournal()) {
                if (task.data.playerId != saveReq.playerId) {
                    response.errorMessage = "profile identity mismatch";
                } else {
                    // Write side keeps its own generations (L64 Base half; the database half checks monotonicity)
                    task.data.writeGen = nextWriteGen(saveReq.playerId, nullptr);
                    response.success = database_->savePlayer(task.data);
                    if (avatar && response.success) avatar->clear_dirty();
                    if (!response.success) {
                        // Rejection does not burn a generation (L120): retries reuse the same
                        // generation - a late write must not use retries to catch up with or
                        // pass the floor (late writes must be accepted)
                        refundWriteGen(saveReq.playerId, task.data.writeGen);
                        response.errorMessage = "database write not confirmed";
                    }
                }
                return protocol::MessageCodec::encode(response, header.sessionId);
            }
            task.createdAtMs = getCurrentTimeMs();

            // Set Saving before appending/enqueuing (only then does worker finalize have a
            // Saving state to write back; setting it later races a fast completion and can
            // leave the anchor stuck in Saving)
            const auto prev = avatar ? avatar->state()
                                     : apollo::game::base::AvatarState::Online;
            if (avatar) {
                avatar->mark_dirty("db_save_request");
                avatar->set_state(apollo::game::base::AvatarState::Saving);
            }
            // Write-ahead (P1-5): land the journal recovery point first, then persist the
            // archive asynchronously - when the merge is refused the payload is carried by
            // the journal segment (the next drain persists it through the queue)
            task.journalSeq = appendJournal(task.data);
            task.callback = [this, playerId = saveReq.playerId,
                             seq = task.journalSeq](bool success) {
                finalizeSave(playerId, success, seq);
            };
            accepted = saveQueue_->enqueue(task);
            if (avatar && !accepted) {
                // Same-player in-flight task merged and skipped: restore the previous state and stay dirty; the payload rides the journal segment
                avatar->set_state(prev);
            }
        }
    }

    if (frozen) {
        response.errorMessage = "player frozen for migration";
        blog().warning("Save rejected for player " + std::to_string(saveReq.playerId)
                       + " (frozen for migration)");
        return protocol::MessageCodec::encode(response, header.sessionId);
    }

    // Simplified handling: return success directly (should really wait for the save to complete)
    response.success = true;

    blog().info("Queued save for player " + std::to_string(saveReq.playerId)
                + (accepted ? "" : " (coalesced)"));

    return protocol::MessageCodec::encode(response, header.sessionId);
}

std::vector<uint8_t> PlayerStore::handleDbQueryRequest(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);

    // Simplified handling
    protocol::DbQueryResponse response;
    response.success = false;
    response.errorMessage = "Not implemented";

    return protocol::MessageCodec::encode(response, header.sessionId);
}

std::vector<uint8_t> PlayerStore::handlePlayerActivateRequest(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());

    auto activateReq = protocol::MessageCodec::decodeBody<protocol::PlayerActivateRequest>(bodyData);

    protocol::PlayerActivateResponse response;
    response.success = false;
    response.playerId = activateReq.playerId;

    if (auto avatar = activatePlayer(activateReq.playerId)) {
        response.success = true;
        response.state = toAvatarStateString(avatar->state());
    } else {
        response.errorMessage = "Failed to activate player avatar";
        blog().warning("Player activation rejected id=" + std::to_string(activateReq.playerId));
    }

    return protocol::MessageCodec::encode(response, header.sessionId);
}

std::vector<uint8_t> PlayerStore::handlePlayerBindSessionRequest(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());

    auto bindReq = protocol::MessageCodec::decodeBody<protocol::PlayerBindSessionRequest>(bodyData);

    protocol::PlayerBindSessionResponse response;
    response.success = false;

    apollo::game::base::SessionBinding binding;
    binding.session_id = bindReq.sessionId;
    binding.gateway_id = bindReq.gatewayId;
    binding.gateway_addr = bindReq.gatewayAddr;
    binding.bind_time_ms = getCurrentTimeMs();
    binding.session_version = bindReq.sessionVersion;  // L116: the binding generation enters the record with the frame

    if (bindSession(bindReq.playerId, binding)) {
        response.success = true;
    } else {
        response.errorMessage = "Failed to bind player session";
    }

    return protocol::MessageCodec::encode(response, header.sessionId);
}

std::vector<uint8_t> PlayerStore::handlePing(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());

    auto ping = protocol::MessageCodec::decodeBody<protocol::Ping>(bodyData);

    protocol::Pong pong;
    pong.timestamp = ping.timestamp;

    return protocol::MessageCodec::encode(pong, header.sessionId);
}

} // namespace player_store

