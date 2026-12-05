// m1_link_server split unit (LAY-008): 932 intent translation face -- contract
// msg id -> legacy frame mirroring (build_legacy_intent, shared m1_link_detail
// face) plus decodeEnvelopeIntent forwarding (reused by the cell executor's
// intent listener).
#include "m1_link_server_impl.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"

#if !defined(_WIN32)

namespace world_app {

namespace m1_link_detail {


// Contract msg id -> legacy type and frame bytes (field order follows the
// contract table, as ruled in the M1 contract batch). false = the id is not on
// this process's assembly face (the dispatcher whitelist already blocks it;
// this is the backstop count).
bool build_legacy_intent(std::uint16_t msg_id, const std::vector<wire::FieldValue>& f,
                         IntentEnvelope& out) {
    out = IntentEnvelope{};
    // The five intent families share two header fields: request_id (the reply
    // correlation key) + session_id (the originating session).
    if (f.size() < 2) {
        return false;
    }
    out.request_id = static_cast<std::uint64_t>(f[0].integer);
    out.session_id = static_cast<protocol::SessionID>(f[1].integer);

    switch (msg_id) {
        case id_of(MsgId::cell_create_entity): {
            if (f.size() != 8) {
                return false;
            }
            protocol::CellCreateEntity msg;
            msg.entityId = static_cast<protocol::EntityID>(f[2].integer);
            msg.entityType = static_cast<protocol::EntityType>(
                static_cast<std::uint8_t>(f[3].integer));
            msg.spaceId = static_cast<protocol::SpaceID>(f[4].integer);
            msg.position = protocol::Position(static_cast<float>(f[5].real),
                                              static_cast<float>(f[6].real),
                                              static_cast<float>(f[7].real));
            out.type = protocol::MessageType::CELL_CREATE_ENTITY;
            out.frame = protocol::MessageCodec::encode(msg, out.session_id);
            return true;
        }
        case id_of(MsgId::cell_destroy_entity): {
            if (f.size() != 3) {
                return false;
            }
            protocol::CellDestroyEntity msg;
            msg.entityId = static_cast<protocol::EntityID>(f[2].integer);
            out.type = protocol::MessageType::CELL_DESTROY_ENTITY;
            out.frame = protocol::MessageCodec::encode(msg, out.session_id);
            return true;
        }
        case id_of(MsgId::cell_entity_move): {
            if (f.size() != 9) {
                return false;
            }
            protocol::CellEntityMove msg;
            msg.entityId = static_cast<protocol::EntityID>(f[2].integer);
            msg.oldPos = protocol::Position(static_cast<float>(f[3].real),
                                            static_cast<float>(f[4].real),
                                            static_cast<float>(f[5].real));
            msg.newPos = protocol::Position(static_cast<float>(f[6].real),
                                            static_cast<float>(f[7].real),
                                            static_cast<float>(f[8].real));
            out.type = protocol::MessageType::CELL_ENTITY_MOVE;
            out.frame = protocol::MessageCodec::encode(msg, out.session_id);
            return true;
        }
        case id_of(MsgId::cell_cross_border): {
            if (f.size() != 8) {
                return false;
            }
            protocol::CellCrossBorder msg;
            msg.entityId = static_cast<protocol::EntityID>(f[2].integer);
            msg.fromSpace = static_cast<protocol::SpaceID>(f[3].integer);
            msg.toSpace = static_cast<protocol::SpaceID>(f[4].integer);
            msg.position = protocol::Position(static_cast<float>(f[5].real),
                                              static_cast<float>(f[6].real),
                                              static_cast<float>(f[7].real));
            out.type = protocol::MessageType::CELL_CROSS_BORDER;
            out.frame = protocol::MessageCodec::encode(msg, out.session_id);
            return true;
        }
        case id_of(MsgId::cell_skill_cast): {
            if (f.size() != 11) {
                return false;
            }
            protocol::CombatSkillCast msg;
            msg.casterId = static_cast<protocol::EntityID>(f[2].integer);
            msg.targetId = static_cast<protocol::EntityID>(f[3].integer);
            msg.skillId = static_cast<std::uint32_t>(f[4].integer);
            msg.casterPos = protocol::Position(static_cast<float>(f[5].real),
                                               static_cast<float>(f[6].real),
                                               static_cast<float>(f[7].real));
            msg.targetPos = protocol::Position(static_cast<float>(f[8].real),
                                               static_cast<float>(f[9].real),
                                               static_cast<float>(f[10].real));
            out.type = protocol::MessageType::COMBAT_SKILL_CAST;
            out.frame = protocol::MessageCodec::encode(msg, out.session_id);
            return true;
        }
        // Party and squad dungeon intent families (P2 real link; contracts
        // 946-951): the two header fields match the cell family (request_id +
        // session_id); business fields map to native protocol frames.
        case id_of(MsgId::party_create_intent): {
            if (f.size() != 2) {
                return false;
            }
            protocol::PartyCreateRequest msg;
            out.type = protocol::MessageType::PARTY_CREATE_REQUEST;
            out.frame = protocol::MessageCodec::encode(msg, out.session_id);
            return true;
        }
        case id_of(MsgId::party_join_intent): {
            if (f.size() != 3) {
                return false;
            }
            protocol::PartyJoinRequest msg;
            msg.partyId = static_cast<protocol::EntityID>(f[2].integer);
            out.type = protocol::MessageType::PARTY_JOIN_REQUEST;
            out.frame = protocol::MessageCodec::encode(msg, out.session_id);
            return true;
        }
        case id_of(MsgId::party_leave_intent): {
            if (f.size() != 3) {
                return false;
            }
            protocol::PartyLeaveRequest msg;
            msg.partyId = static_cast<protocol::EntityID>(f[2].integer);
            out.type = protocol::MessageType::PARTY_LEAVE_REQUEST;
            out.frame = protocol::MessageCodec::encode(msg, out.session_id);
            return true;
        }
        case id_of(MsgId::squad_launch_intent): {
            if (f.size() != 4) {
                return false;
            }
            protocol::SquadLaunch msg;
            msg.partyId = static_cast<protocol::EntityID>(f[2].integer);
            msg.mapId = static_cast<protocol::EntityID>(f[3].integer);
            out.type = protocol::MessageType::SQUAD_LAUNCH;
            out.frame = protocol::MessageCodec::encode(msg, out.session_id);
            return true;
        }
        case id_of(MsgId::squad_enter_intent): {
            if (f.size() != 3) {
                return false;
            }
            protocol::SquadEnter msg;
            msg.partyId = static_cast<protocol::EntityID>(f[2].integer);
            out.type = protocol::MessageType::SQUAD_ENTER;
            out.frame = protocol::MessageCodec::encode(msg, out.session_id);
            return true;
        }
        case id_of(MsgId::squad_start_intent): {
            if (f.size() != 3) {
                return false;
            }
            protocol::SquadStart msg;
            msg.partyId = static_cast<protocol::EntityID>(f[2].integer);
            out.type = protocol::MessageType::SQUAD_START;
            out.frame = protocol::MessageCodec::encode(msg, out.session_id);
            return true;
        }
        case id_of(MsgId::squad_kill_intent): {
            if (f.size() != 4) {
                return false;
            }
            protocol::SquadKill msg;
            msg.partyId = static_cast<protocol::EntityID>(f[2].integer);
            msg.monsterEntityId = static_cast<protocol::EntityID>(f[3].integer);
            out.type = protocol::MessageType::SQUAD_KILL;
            out.frame = protocol::MessageCodec::encode(msg, out.session_id);
            return true;
        }
        default:
            return false;
    }
}


} // namespace m1_link_detail


bool decodeEnvelopeIntent(const std::vector<std::uint8_t>& payload,
                          IntentEnvelope& out) {
    // Unpack the raw payload of a 932 internal_envelope (reused by the cell
    // executor's intent listener). build_legacy_intent and the anonymous-namespace
    // symbols are visible within the same TU (anonymous namespace has TU linkage),
    // so this only forwards externally -- cellServer does not compile the
    // WorldApp manager shell, but m1_link_server.cpp is compiled into both targets.
    trace::EnvelopeFields env;
    if (!trace::unpack_envelope(payload.data(), payload.size(), env)) {
        return false;
    }
    std::uint16_t inner_id = 0;
    const std::uint8_t* body = nullptr;
    std::size_t body_size = 0;
    if (!trace::split_payload(env.payload, inner_id, body, body_size)) {
        return false;
    }
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(inner_id, body, body_size, fields)) {
        return false;
    }
    if (!build_legacy_intent(inner_id, fields, out)) {
        return false;
    }
    if (env.trace.has_trace()) {
        out.trace = env.trace;
    }
    out.received_ms = trace::now_ms();
    return true;
}

void decodeEnvelopeRoutingHints(const std::vector<std::uint8_t>& payload,
                                std::uint64_t& space_id, std::uint64_t& cell_id) {
    // Routing hint extraction (multi-cell batch): unpack failure = no hints
    // (0/0) -- World falls back to the first ready cell. Envelope trace
    // encode/decode knowledge is consolidated in the wire unit; WorldApp does
    // not reference envelope headers directly.
    space_id = 0;
    cell_id = 0;
    trace::EnvelopeFields env;
    if (trace::unpack_envelope(payload.data(), payload.size(), env)) {
        space_id = env.space_id;
        cell_id = env.cell_id;
    }
}


} // namespace world_app

#endif // !_WIN32

