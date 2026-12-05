#include "world_app/cell_app.hpp"
#include "player_store/business_wire.hpp"
#include "player_store/store_dial.hpp"
#include "apollo/core/log/log_manager.h"
#include "apollo/net/linktrace/span_emitter.hpp"
#include "apollo/protocol/messages.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/game/world/instance.hpp"
#include "apollo/game/world/scene.hpp"
#include "apollo/game/world/scene_transfer.hpp"
#include "apollo/script/script_runtime.hpp"
#include "apollo_contract.h"
#include <algorithm>
#include <fstream>
#include <optional>
#include <stdexcept>

#include "cell_app_detail.hpp"

namespace world_app {

namespace protocol = apollo::protocol;

namespace {

// Log outlet alias carried over in this TU (LAY-001 split face; single definition in cell_app.cpp)
apollo::core::log::Logger& worldLog() {
    return cell_detail::world_log();
}

} // namespace

std::uint64_t CellApp::resolveIntentPlayer(std::uint64_t session_id) const {
    if (!worldSessionManager_) return 0;
    const auto session = worldSessionManager_->find_session(session_id);
    if (!session) return 0;
    return session->player_id().value();
}

void CellApp::deliverPartyResult(std::uint64_t session_id, std::int32_t op,
                                 std::int32_t code, std::uint64_t party_id) {
    protocol::PartyResult msg;
    msg.op = op;
    msg.code = code;
    msg.partyId = party_id;
    deliverToClient(session_id, protocol::MessageCodec::encode(msg, session_id));
}

void CellApp::deliverSquadResult(std::uint64_t session_id, std::int32_t op,
                                 std::int32_t code,
                                 const squad_instance::ActiveSquadInstance* binding) {
    protocol::SquadResult msg;
    msg.op = op;
    msg.code = code;
    msg.partyId = binding ? binding->party_id : 0;
    msg.instanceId = binding ? binding->instance_id : 0;
    msg.worldId = binding ? binding->world_id : 0;
    msg.sceneId = binding ? binding->scene_id : 0;
    deliverToClient(session_id, protocol::MessageCodec::encode(msg, session_id));
}

void CellApp::deliverSquadStateToParty(std::uint64_t party_id) {
    const auto* binding = squadInstanceService_ ? squadInstanceService_->find_by_party(party_id)
                                                : nullptr;
    if (!binding || !world_ || !worldSessionManager_) return;
    const auto* instance = world_->find_instance(binding->instance_id);
    if (!instance) return;
    const auto progress = squadInstanceService_->gameplay(party_id);

    protocol::SquadState msg;
    msg.partyId = binding->party_id;
    msg.instanceId = binding->instance_id;
    msg.phase = static_cast<std::int32_t>(instance->state());
    msg.monstersDefeated = progress ? progress->monsters_defeated : 0;
    msg.ticks = static_cast<protocol::EntityID>(instance->tick_count());
    msg.goalSet = progress && progress->goal_set ? 1 : 0;
    if (progress) {
        msg.monsters.assign(progress->monsters_alive.begin(),
                            progress->monsters_alive.end());
    }

    // Broadcast state to all roster members: only members resolved to a session receive it (offline members are pushed later via the recovery face)
    for (const auto member : binding->members) {
        const auto session = worldSessionManager_->find_by_player(
            apollo::game::core::PlayerId{member});
        if (!session) continue;
        deliverToClient(session->session_id(),
                        protocol::MessageCodec::encode(msg, session->session_id()));
    }
}

std::vector<uint8_t> CellApp::handlePartyCreate(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    const auto player_id = resolveIntentPlayer(header.sessionId);
    if (player_id == 0) {
        worldLog().warning("party create from unknown session "
                           + std::to_string(header.sessionId));
        return {};
    }
    // Server assigns party_id (contract 23 semantics); the first member is the leader
    const auto party_id = nextPartyId_++;
    const auto* party = squadParties_.create(party_id, player_id);
    deliverPartyResult(header.sessionId,
                       static_cast<std::int32_t>(protocol::SquadOp::PARTY_CREATE),
                       party != nullptr ? 0 : 2001, party_id);
    return {};
}

std::vector<uint8_t> CellApp::handlePartyJoin(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());
    auto msg = protocol::MessageCodec::decodeBody<protocol::PartyJoinRequest>(bodyData);

    const auto player_id = resolveIntentPlayer(header.sessionId);
    if (player_id == 0) {
        worldLog().warning("party join from unknown session "
                           + std::to_string(header.sessionId));
        return {};
    }
    auto* party = squadParties_.find(msg.partyId);
    std::int32_t code = 0;
    if (party == nullptr) {
        code = 1101;  // squad_party_not_found
    } else if (party->has_member(player_id)) {
        code = 1111;  // squad_duplicate_enter
    } else if (!party->add_member(player_id)) {
        code = 1103;  // squad_party_too_large
    }
    deliverPartyResult(header.sessionId,
                       static_cast<std::int32_t>(protocol::SquadOp::PARTY_JOIN), code,
                       msg.partyId);
    return {};
}

std::vector<uint8_t> CellApp::handlePartyLeave(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());
    auto msg = protocol::MessageCodec::decodeBody<protocol::PartyLeaveRequest>(bodyData);

    const auto player_id = resolveIntentPlayer(header.sessionId);
    if (player_id == 0) {
        worldLog().warning("party leave from unknown session "
                           + std::to_string(header.sessionId));
        return {};
    }
    std::int32_t code = 0;
    switch (squadInstanceService_->leave(msg.partyId, player_id)) {
        case squad_instance::SquadInstanceService::LeaveError::Ok: break;
        case squad_instance::SquadInstanceService::LeaveError::NoBinding: code = 1108; break;
        case squad_instance::SquadInstanceService::LeaveError::NotLocal: code = 2001; break;
        case squad_instance::SquadInstanceService::LeaveError::NotRoster: code = 1109; break;
        case squad_instance::SquadInstanceService::LeaveError::NotInInstance: code = 1117; break;
    }
    // Instance removal is the D11 credential re-arm (single-consumption right
    // restored within the validity period) — the re-entry acceptance face is
    // handleSquadEnter; nothing further to push here.
    deliverPartyResult(header.sessionId,
                       static_cast<std::int32_t>(protocol::SquadOp::PARTY_LEAVE), code,
                       msg.partyId);
    return {};
}

std::vector<uint8_t> CellApp::handleSquadLaunch(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());
    auto msg = protocol::MessageCodec::decodeBody<protocol::SquadLaunch>(bodyData);

    const auto player_id = resolveIntentPlayer(header.sessionId);
    if (player_id == 0) {
        worldLog().warning("squad launch from unknown session "
                           + std::to_string(header.sessionId));
        return {};
    }
    squad_instance::LaunchRequest launch;
    launch.party_id = msg.partyId;
    launch.requester_id = player_id;
    launch.map_id = msg.mapId != 0 ? msg.mapId : 1;

    const auto result = squadInstanceService_->launch(launch);
    std::int32_t code = 0;
    switch (result.error) {
        case squad_instance::LaunchError::Ok: break;
        case squad_instance::LaunchError::InvalidRequest: code = 1100; break;
        case squad_instance::LaunchError::PartyNotFound: code = 1101; break;
        case squad_instance::LaunchError::NotLeader: code = 1102; break;
        case squad_instance::LaunchError::PartyTooLarge: code = 1103; break;
        case squad_instance::LaunchError::MemberOffline: code = 1104; break;
        case squad_instance::LaunchError::MemberBusy: code = 1105; break;
        case squad_instance::LaunchError::NoWorldCapacity: code = 1106; break;
        case squad_instance::LaunchError::SpawnRejected: code = 1107; break;
        case squad_instance::LaunchError::Draining: code = 1118; break;
    }
    const auto* binding = squadInstanceService_->find_by_party(msg.partyId);
    // Issuer=Base acceptance reroute (04 §4.3 batch ④): a launch accepted under
    // the flag sends no self-signed credential — the roster snapshot goes
    // upstream as 972 over the registration connection (World relays to Base;
    // eligibility stamping → capacity reservation → the per-member 976 push-down
    // re-enters through onSquadCredential). Until the credential lands, enter
    // reports CredentialMissing (1119) — the asynchronous window between
    // acceptance and eligibility stamping.
    if (code == 0 && config_.squadCredentialsViaBase && binding != nullptr
        && egress_) {
        std::string members_csv;
        for (std::size_t i = 0; i < binding->members.size(); ++i) {
            if (i != 0) members_csv += ',';
            members_csv += std::to_string(binding->members[i]);
        }
        const auto request_id = nextSquadValidationId_++;
        pendingSquadValidations_.emplace(request_id, msg.partyId);
        egress_->sendSquadValidationRequest(
            request_id, msg.partyId, binding->instance_id,
            static_cast<std::uint64_t>(config_.cellId), members_csv);
        squadValidationsSent_.fetch_add(1, std::memory_order_release);
    }
    deliverSquadResult(header.sessionId,
                       static_cast<std::int32_t>(protocol::SquadOp::SQUAD_LAUNCH), code, binding);
    if (code == 0) deliverSquadStateToParty(msg.partyId);
    return {};
}

void CellApp::onSquadValidationReply(const SquadValidationReplyRecord& record) {
    // 973 verdict close-out (kernel thread = pre-tick pump context, the same
    // single-writer domain as the squad service): the pending entry is removed
    // either way — accepted lets the capacity chain continue (974/975/976);
    // rejected means no credential will ever arrive (the members keep hitting
    // CredentialMissing until the instance closes out; the party-facing failure
    // surfacing rides a later batch). Unknown/replayed correlation id = silent.
    const auto it = pendingSquadValidations_.find(record.request_id);
    if (it == pendingSquadValidations_.end()) {
        return;
    }
    pendingSquadValidations_.erase(it);
    if (!record.accepted) {
        squadValidationRejections_.fetch_add(1, std::memory_order_release);
        worldLog().warning("squad validation rejected: request="
                           + std::to_string(record.request_id)
                           + " code=" + std::to_string(record.code)
                           + " failed=" + record.failed_members);
    }
}

void CellApp::onSquadCredential(const SquadCredentialRecord& record) {
    // 976 wire credential ingest (kernel thread): stored verbatim (credential
    // id/timestamps/issuer are assigned by the issuing Base); enter admission's
    // five gates keep running on the same face. Duplicate credential id = replay
    // drop (ingest returns false, not counted).
    squad_instance::AdmissionCredential credential;
    credential.credential_id = record.credential_id;
    credential.player_id = record.player_id;
    credential.squad_id = record.squad_id;
    credential.target_instance = record.instance_id;
    credential.target_cell = record.cell_id;
    credential.roster_hash = record.roster_hash;
    credential.issued_at = record.issued_at;
    credential.expires_at = record.expires_at;
    credential.issuer = record.issuer;
    if (squadInstanceService_ &&
        squadInstanceService_->ingest_admission_credential(credential)) {
        squadCredentialsIngested_.fetch_add(1, std::memory_order_release);
    }
}

std::vector<uint8_t> CellApp::handleSquadEnter(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());
    auto msg = protocol::MessageCodec::decodeBody<protocol::SquadEnter>(bodyData);

    const auto player_id = resolveIntentPlayer(header.sessionId);
    if (player_id == 0) {
        worldLog().warning("squad enter from unknown session "
                           + std::to_string(header.sessionId));
        return {};
    }
    std::int32_t code = 0;
    switch (squadInstanceService_->enter(msg.partyId, player_id)) {
        case squad_instance::SquadInstanceService::EnterError::Ok: break;
        case squad_instance::SquadInstanceService::EnterError::NoBinding: code = 1108; break;
        case squad_instance::SquadInstanceService::EnterError::NotLocal: code = 2001; break;
        case squad_instance::SquadInstanceService::EnterError::NotRoster: code = 1109; break;
        case squad_instance::SquadInstanceService::EnterError::StateRejected: code = 1110; break;
        case squad_instance::SquadInstanceService::EnterError::Duplicate: code = 1111; break;
        case squad_instance::SquadInstanceService::EnterError::NotLeader: code = 1102; break;
        case squad_instance::SquadInstanceService::EnterError::NotAllEntered: code = 1112; break;
        case squad_instance::SquadInstanceService::EnterError::CredentialMissing: code = 1119; break;
        case squad_instance::SquadInstanceService::EnterError::CredentialExpired: code = 1120; break;
        case squad_instance::SquadInstanceService::EnterError::CredentialNotTarget: code = 1121; break;
        case squad_instance::SquadInstanceService::EnterError::CredentialConsumed: code = 1122; break;
        case squad_instance::SquadInstanceService::EnterError::CredentialRosterChanged: code = 1123; break;
    }
    const auto* binding = squadInstanceService_->find_by_party(msg.partyId);
    deliverSquadResult(header.sessionId,
                       static_cast<std::int32_t>(protocol::SquadOp::SQUAD_ENTER), code, binding);
    if (code == 0) deliverSquadStateToParty(msg.partyId);
    return {};
}

std::vector<uint8_t> CellApp::handleSquadStart(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());
    auto msg = protocol::MessageCodec::decodeBody<protocol::SquadStart>(bodyData);

    const auto player_id = resolveIntentPlayer(header.sessionId);
    if (player_id == 0) {
        worldLog().warning("squad start from unknown session "
                           + std::to_string(header.sessionId));
        return {};
    }
    std::int32_t code = 0;
    switch (squadInstanceService_->start_gameplay(msg.partyId, player_id)) {
        case squad_instance::SquadInstanceService::EnterError::Ok: break;
        case squad_instance::SquadInstanceService::EnterError::NoBinding: code = 1108; break;
        case squad_instance::SquadInstanceService::EnterError::NotLocal: code = 2001; break;
        case squad_instance::SquadInstanceService::EnterError::NotRoster: code = 1109; break;
        case squad_instance::SquadInstanceService::EnterError::StateRejected: code = 1110; break;
        case squad_instance::SquadInstanceService::EnterError::Duplicate: code = 1111; break;
        case squad_instance::SquadInstanceService::EnterError::NotLeader: code = 1102; break;
        case squad_instance::SquadInstanceService::EnterError::NotAllEntered: code = 1112; break;
        case squad_instance::SquadInstanceService::EnterError::CredentialMissing: code = 1119; break;
        case squad_instance::SquadInstanceService::EnterError::CredentialExpired: code = 1120; break;
        case squad_instance::SquadInstanceService::EnterError::CredentialNotTarget: code = 1121; break;
        case squad_instance::SquadInstanceService::EnterError::CredentialConsumed: code = 1122; break;
        case squad_instance::SquadInstanceService::EnterError::CredentialRosterChanged: code = 1123; break;
    }
    if (code == 0) {
        // Host gameplay content (skeleton): set default goal + first monster wave on launch
        // (kill quota/wave numbers come with the gameplay batch; this batch connects the full
        // chain of kill reporting -> battle score -> settlement).
        squad_instance::GameplayGoal goal;
        goal.monsters_to_defeat = kHostGoalMonsters;
        goal.timeout_ticks = kHostGoalTimeoutTicks;
        (void)squadInstanceService_->set_goal(msg.partyId, goal);
        (void)squadInstanceService_->spawn_wave(msg.partyId, kHostGoalMonsters);
    }
    const auto* binding = squadInstanceService_->find_by_party(msg.partyId);
    deliverSquadResult(header.sessionId,
                       static_cast<std::int32_t>(protocol::SquadOp::SQUAD_START), code, binding);
    if (code == 0) deliverSquadStateToParty(msg.partyId);
    return {};
}

std::vector<uint8_t> CellApp::handleSquadKill(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());
    auto msg = protocol::MessageCodec::decodeBody<protocol::SquadKill>(bodyData);

    const auto player_id = resolveIntentPlayer(header.sessionId);
    if (player_id == 0) {
        worldLog().warning("squad kill from unknown session "
                           + std::to_string(header.sessionId));
        return {};
    }
    std::int32_t code = 0;
    switch (squadInstanceService_->report_monster_defeated(
        msg.partyId, msg.monsterEntityId, player_id)) {
        case squad_instance::SquadInstanceService::GameplayError::Ok: break;
        case squad_instance::SquadInstanceService::GameplayError::NoBinding: code = 1108; break;
        case squad_instance::SquadInstanceService::GameplayError::NotLocal: code = 2001; break;
        case squad_instance::SquadInstanceService::GameplayError::NotRunning: code = 1114; break;
        case squad_instance::SquadInstanceService::GameplayError::InvalidRequest: code = 1100; break;
        case squad_instance::SquadInstanceService::GameplayError::InvalidGoal: code = 1113; break;
        case squad_instance::SquadInstanceService::GameplayError::AlreadySet: code = 1113; break;
        case squad_instance::SquadInstanceService::GameplayError::NoGoal: code = 1114; break;
        case squad_instance::SquadInstanceService::GameplayError::WaveTooLarge: code = 1115; break;
        case squad_instance::SquadInstanceService::GameplayError::UnknownMonster: code = 1116; break;
    }
    const auto* binding = squadInstanceService_->find_by_party(msg.partyId);
    deliverSquadResult(header.sessionId,
                       static_cast<std::int32_t>(protocol::SquadOp::SQUAD_KILL), code, binding);
    if (code == 0) deliverSquadStateToParty(msg.partyId);
    return {};
}

void CellApp::driveSquadGameplay(double delta_seconds) {
    if (!squadInstanceService_ || !world_) return;
    // Advance every local Running instance tick by tick (remote bindings are carried as
    // cross-process entries); finishing instances are closed out (dismiss: remove players ->
    // terminal-state chain -> double reclaim). Iteration over a snapshot - closeout mutates
    // the binding table.
    for (const auto& binding : squadInstanceService_->activeBindings()) {
        if (binding.world_id != worldId_) continue;
        auto* instance = world_->find_instance(binding.instance_id);
        if (instance == nullptr) continue;
        if (instance->state() == apollo::game::world::Instance::State::Running) {
            (void)squadInstanceService_->advance_tick(binding.party_id, 1, delta_seconds);
            instance = world_->find_instance(binding.instance_id);
            if (instance == nullptr) continue;  // failure-path closeout may already have reclaimed it
        }
        const auto state = instance->state();
        if (state >= apollo::game::world::Instance::State::Finishing &&
            state != apollo::game::world::Instance::State::Destroyed) {
            // capture terminal-ack data before dismiss (binding/instance are released during closeout)
            const auto party_id = binding.party_id;
            const auto instance_id = binding.instance_id;
            const auto members = binding.members;
            if (!squadInstanceService_->dismiss(party_id)) continue;
            protocol::SquadState final;
            final.partyId = party_id;
            final.instanceId = instance_id;
            final.phase = static_cast<std::int32_t>(
                apollo::game::world::Instance::State::Destroyed);
            final.monstersDefeated = 0;
            final.ticks = 0;
            final.goalSet = 0;
            for (const auto member : members) {
                const auto session = worldSessionManager_->find_by_player(
                    apollo::game::core::PlayerId{member});
                if (!session) continue;
                deliverToClient(session->session_id(),
                                protocol::MessageCodec::encode(
                                    final, session->session_id()));
            }
        }
    }
}

void CellApp::driveSettlementRedrive() {
    // disabled (settlementRedriveMs <= 0 = one startup scan only): do not enter the hook.
    if (!squadInstanceService_ || config_.settlementRedriveMs <= 0) return;
    // wiring observation face (incremented on the kernel thread; tests assert the hook entered gameLoop)
    settlementRedriveCalls_.fetch_add(1, std::memory_order_release);
    // Redrive logic (cadence gate + Base link gate + intent resend) is covered by the
    // maybe_redrive_pending unit test - this hook only passes the game tick's now and the
    // dialed link state into it (Base link not up: dial wiring absent or peer not kUp).
    (void)squadInstanceService_->maybe_redrive_pending(
        std::chrono::milliseconds(config_.settlementRedriveMs),
        std::chrono::steady_clock::now(),
        baseBusinessDial_ != nullptr && baseBusinessDial_->peerUp());
}

} // namespace world_app
