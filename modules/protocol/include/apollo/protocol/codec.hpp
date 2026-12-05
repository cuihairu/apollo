#pragma once

#include "apollo/protocol/messages.hpp"
#include <stdexcept>
#include <vector>
#include <string>
#include <atomic>
#include <cstring>
#include <memory>
#include <functional>

namespace apollo {
namespace protocol {

//==============================================================================
// Message codec
//==============================================================================

class MessageCodec {
public:
    //==========================================================================
    // Encoding
    //==========================================================================

    // Encode the message header
    static std::vector<uint8_t> encodeHeader(const MessageHeader& header) {
        std::vector<uint8_t> buffer(sizeof(MessageHeader));
        std::memcpy(buffer.data(), &header, sizeof(MessageHeader));
        return buffer;
    }

    // Encode a message (header added automatically)
    template<typename T>
    static std::vector<uint8_t> encode(const T& msg, SessionID sessionId = 0) {
        // Serialize the message body
        auto body = encodeBody(msg);

        // Build the message header
        MessageHeader header;
        header.magic = MessageHeader::MAGIC;
        header.version = MessageHeader::CURRENT_VERSION;
        header.type = static_cast<uint16_t>(T::TYPE);
        header.length = static_cast<uint32_t>(body.size());
        header.sequence = nextSequence();
        header.sessionId = sessionId;

        // Combine header and body
        std::vector<uint8_t> result;
        result.reserve(sizeof(MessageHeader) + body.size());
        auto headerData = encodeHeader(header);
        result.insert(result.end(), headerData.begin(), headerData.end());
        result.insert(result.end(), body.begin(), body.end());

        return result;
    }

    // Encode the message body
    static std::vector<uint8_t> encodeBody(const LoginRequest& msg);
    static std::vector<uint8_t> encodeBody(const LoginResponse& msg);
    static std::vector<uint8_t> encodeBody(const GatewayAssignRequest& msg);
    static std::vector<uint8_t> encodeBody(const GatewayAssignResponse& msg);
    static std::vector<uint8_t> encodeBody(const GatewayClientDisconnect& msg);
    static std::vector<uint8_t> encodeBody(const CellCreateEntity& msg);
    static std::vector<uint8_t> encodeBody(const CellDestroyEntity& msg);
    static std::vector<uint8_t> encodeBody(const CellEntityMove& msg);
    static std::vector<uint8_t> encodeBody(const CellCrossBorder& msg);
    static std::vector<uint8_t> encodeBody(const CombatSkillCast& msg);
    static std::vector<uint8_t> encodeBody(const CombatDamage& msg);
    static std::vector<uint8_t> encodeBody(const ChatMessage& msg);
    static std::vector<uint8_t> encodeBody(const Ping& msg);
    static std::vector<uint8_t> encodeBody(const Pong& msg);
    static std::vector<uint8_t> encodeBody(const ErrorMessage& msg);
    static std::vector<uint8_t> encodeBody(const DbLoadRequest& msg);
    static std::vector<uint8_t> encodeBody(const DbLoadResponse& msg);
    static std::vector<uint8_t> encodeBody(const DbSaveRequest& msg);
    static std::vector<uint8_t> encodeBody(const DbSaveResponse& msg);
    static std::vector<uint8_t> encodeBody(const DbQueryRequest& msg);
    static std::vector<uint8_t> encodeBody(const DbQueryResponse& msg);
    static std::vector<uint8_t> encodeBody(const PlayerActivateRequest& msg);
    static std::vector<uint8_t> encodeBody(const PlayerActivateResponse& msg);
    static std::vector<uint8_t> encodeBody(const PlayerBindSessionRequest& msg);
    static std::vector<uint8_t> encodeBody(const PlayerBindSessionResponse& msg);
    static std::vector<uint8_t> encodeBody(const PlayerAssignWorldRequest& msg);
    static std::vector<uint8_t> encodeBody(const PlayerAssignWorldResponse& msg);
    static std::vector<uint8_t> encodeBody(const PlayerResolveRouteRequest& msg);
    static std::vector<uint8_t> encodeBody(const PlayerResolveRouteResponse& msg);
    static std::vector<uint8_t> encodeBody(const PartyCreateRequest& msg);
    static std::vector<uint8_t> encodeBody(const PartyJoinRequest& msg);
    static std::vector<uint8_t> encodeBody(const PartyLeaveRequest& msg);
    static std::vector<uint8_t> encodeBody(const SquadLaunch& msg);
    static std::vector<uint8_t> encodeBody(const SquadEnter& msg);
    static std::vector<uint8_t> encodeBody(const SquadStart& msg);
    static std::vector<uint8_t> encodeBody(const SquadKill& msg);
    static std::vector<uint8_t> encodeBody(const PartyResult& msg);
    static std::vector<uint8_t> encodeBody(const SquadResult& msg);
    static std::vector<uint8_t> encodeBody(const SquadState& msg);

    //==========================================================================
    // Decoding
    //==========================================================================

    // Parse the message header
    static MessageHeader parseHeader(const std::vector<uint8_t>& data) {
        if (data.size() < sizeof(MessageHeader)) {
            throw std::runtime_error("message header truncated");
        }
        MessageHeader header;
        std::memcpy(&header, data.data(), sizeof(MessageHeader));
        if (header.magic != MessageHeader::MAGIC) {
            throw std::runtime_error("message header magic mismatch");
        }
        return header;
    }

    // Parse the message header (pointer)
    static MessageHeader parseHeader(const uint8_t* data, size_t size) {
        if (size < sizeof(MessageHeader)) {
            throw std::runtime_error("message header truncated");
        }
        MessageHeader header;
        std::memcpy(&header, data, sizeof(MessageHeader));
        if (header.magic != MessageHeader::MAGIC) {
            throw std::runtime_error("message header magic mismatch");
        }
        return header;
    }

    // Decode the message body
    template<typename T>
    static T decodeBody(const std::vector<uint8_t>& data) {
        T msg;
        decodeBody(data, msg);
        return msg;
    }

    // Decode the message body (by reference)
    static void decodeBody(const std::vector<uint8_t>& data, LoginRequest& msg);
    static void decodeBody(const std::vector<uint8_t>& data, LoginResponse& msg);
    static void decodeBody(const std::vector<uint8_t>& data, GatewayAssignRequest& msg);
    static void decodeBody(const std::vector<uint8_t>& data, GatewayAssignResponse& msg);
    static void decodeBody(const std::vector<uint8_t>& data, GatewayClientDisconnect& msg);
    static void decodeBody(const std::vector<uint8_t>& data, CellCreateEntity& msg);
    static void decodeBody(const std::vector<uint8_t>& data, CellDestroyEntity& msg);
    static void decodeBody(const std::vector<uint8_t>& data, CellEntityMove& msg);
    static void decodeBody(const std::vector<uint8_t>& data, CellCrossBorder& msg);
    static void decodeBody(const std::vector<uint8_t>& data, CombatSkillCast& msg);
    static void decodeBody(const std::vector<uint8_t>& data, CombatDamage& msg);
    static void decodeBody(const std::vector<uint8_t>& data, ChatMessage& msg);
    static void decodeBody(const std::vector<uint8_t>& data, Ping& msg);
    static void decodeBody(const std::vector<uint8_t>& data, Pong& msg);
    static void decodeBody(const std::vector<uint8_t>& data, ErrorMessage& msg);
    static void decodeBody(const std::vector<uint8_t>& data, DbLoadRequest& msg);
    static void decodeBody(const std::vector<uint8_t>& data, DbLoadResponse& msg);
    static void decodeBody(const std::vector<uint8_t>& data, DbSaveRequest& msg);
    static void decodeBody(const std::vector<uint8_t>& data, DbSaveResponse& msg);
    static void decodeBody(const std::vector<uint8_t>& data, DbQueryRequest& msg);
    static void decodeBody(const std::vector<uint8_t>& data, DbQueryResponse& msg);
    static void decodeBody(const std::vector<uint8_t>& data, PlayerActivateRequest& msg);
    static void decodeBody(const std::vector<uint8_t>& data, PlayerActivateResponse& msg);
    static void decodeBody(const std::vector<uint8_t>& data, PlayerBindSessionRequest& msg);
    static void decodeBody(const std::vector<uint8_t>& data, PlayerBindSessionResponse& msg);
    static void decodeBody(const std::vector<uint8_t>& data, PlayerAssignWorldRequest& msg);
    static void decodeBody(const std::vector<uint8_t>& data, PlayerAssignWorldResponse& msg);
    static void decodeBody(const std::vector<uint8_t>& data, PlayerResolveRouteRequest& msg);
    static void decodeBody(const std::vector<uint8_t>& data, PlayerResolveRouteResponse& msg);
    static void decodeBody(const std::vector<uint8_t>& data, PartyJoinRequest& msg);
    static void decodeBody(const std::vector<uint8_t>& data, PartyLeaveRequest& msg);
    static void decodeBody(const std::vector<uint8_t>& data, SquadLaunch& msg);
    static void decodeBody(const std::vector<uint8_t>& data, SquadEnter& msg);
    static void decodeBody(const std::vector<uint8_t>& data, SquadStart& msg);
    static void decodeBody(const std::vector<uint8_t>& data, SquadKill& msg);
    static void decodeBody(const std::vector<uint8_t>& data, PartyResult& msg);
    static void decodeBody(const std::vector<uint8_t>& data, SquadResult& msg);
    static void decodeBody(const std::vector<uint8_t>& data, SquadState& msg);

    //==========================================================================
    // Helpers
    //==========================================================================

    static uint64_t nextSequence() {
        static std::atomic<uint64_t> seq{1};
        return seq.fetch_add(1);
    }

private:
    // String encoding
    static std::vector<uint8_t> encodeString(const std::string& str) {
        uint32_t len = static_cast<uint32_t>(str.size());
        std::vector<uint8_t> result(sizeof(uint32_t) + len);
        std::memcpy(result.data(), &len, sizeof(uint32_t));
        if (!str.empty()) {
            std::memcpy(result.data() + sizeof(uint32_t), str.data(), len);
        }
        return result;
    }

    // String decoding
    static std::string decodeString(const uint8_t*& ptr, const uint8_t* end) {
        if (ptr + sizeof(uint32_t) > end) {
            throw std::runtime_error("string length truncated");
        }
        uint32_t len;
        std::memcpy(&len, ptr, sizeof(uint32_t));
        ptr += sizeof(uint32_t);

        if (ptr + len > end) {
            throw std::runtime_error("string body truncated");
        }

        std::string result(ptr, ptr + len);
        ptr += len;
        return result;
    }
};

//==============================================================================
// Convenience macros
//==============================================================================

#define BW_ENCODE_REQUEST(Type, msg, sessionId) \
    apollo::protocol::MessageCodec::encode(msg, sessionId)

#define BW_DECODE_REQUEST(Type, data) \
    apollo::protocol::MessageCodec::decodeBody<Type>(data)

} // namespace protocol
} // namespace apollo
