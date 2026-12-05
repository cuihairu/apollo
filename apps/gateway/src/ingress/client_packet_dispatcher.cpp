#include "gateway/ingress/client_packet_dispatcher.hpp"

#include "apollo/protocol/codec.hpp"

namespace gateway {

ClientPacketDispatchResult ClientPacketDispatcher::dispatch(std::span<const std::uint8_t> payload) const {
    if (payload.size() < sizeof(apollo::protocol::MessageHeader)) {
        return {};
    }

    const std::vector<std::uint8_t> buffer(payload.begin(), payload.end());
    apollo::protocol::MessageHeader header;
    try {
        header = apollo::protocol::MessageCodec::parseHeader(buffer);
    } catch (const std::exception&) {
        return {};
    }
    const auto messageType = static_cast<apollo::protocol::MessageType>(header.type);

    if (messageType == apollo::protocol::MessageType::PING) {
        return {ClientPacketKind::Heartbeat, messageType};
    }

    if (messageType == apollo::protocol::MessageType::CHAT_MESSAGE) {
        return {ClientPacketKind::Chat, messageType};
    }

    // Client admission (login-flow entry frames): the client exchanges a
    // login-issued ticket at the gateway for a session binding
    // (login-flow: login side LOGIN_REQUEST → ticket → gateway side
    // GATEWAY_ASSIGN_REQUEST admission). LOGIN_REQUEST belongs to the login
    // process — the gateway side declines it explicitly (does not silently
    // land it as a Base frame) so the client can read the reason.
    if (messageType == apollo::protocol::MessageType::GATEWAY_ASSIGN_REQUEST ||
        messageType == apollo::protocol::MessageType::LOGIN_REQUEST) {
        return {ClientPacketKind::Login, messageType};
    }

    if (isWorldMessage(messageType)) {
        return {ClientPacketKind::World, messageType};
    }

    return {ClientPacketKind::Base, messageType};
}

bool ClientPacketDispatcher::isWorldMessage(apollo::protocol::MessageType messageType) {
    using MessageType = apollo::protocol::MessageType;

    switch (messageType) {
        case MessageType::CELL_CREATE_ENTITY:
        case MessageType::CELL_DESTROY_ENTITY:
        case MessageType::CELL_ENTITY_ENTER:
        case MessageType::CELL_ENTITY_LEAVE:
        case MessageType::CELL_ENTITY_MOVE:
        case MessageType::CELL_ENTITY_PROPERTY:
        case MessageType::CELL_CROSS_BORDER:
        case MessageType::COMBAT_SKILL_CAST:
        case MessageType::COMBAT_DAMAGE:
        case MessageType::COMBAT_HEAL:
        case MessageType::COMBAT_DEATH:
        // Party and squad instance family (P2 real path): executed via the World acceptance surface.
        case MessageType::PARTY_CREATE_REQUEST:
        case MessageType::PARTY_JOIN_REQUEST:
        case MessageType::PARTY_LEAVE_REQUEST:
        case MessageType::SQUAD_LAUNCH:
        case MessageType::SQUAD_ENTER:
        case MessageType::SQUAD_START:
        case MessageType::SQUAD_KILL:
            return true;

        default:
            return false;
    }
}

} // namespace gateway
