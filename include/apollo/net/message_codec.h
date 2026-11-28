#pragma once

#include <cstdint>
#include <vector>
#include <memory>
#include <functional>
#include <unordered_map>
#include <stdexcept>
#include "apollo/utils/loop_buffer.h"

// Protobuf forward declaration (global namespace)
namespace google { namespace protobuf { class Message; } }

namespace apollo {
namespace net {

/// Message exception
class MessageException : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/// Message header
struct MessageHeader {
    uint32_t length;      // payload length (excluding the header)
    uint16_t msgId;       // message ID
    uint32_t seq;         // sequence number
    uint16_t flags;       // flag bits

    enum Flags {
        None = 0,
        Compressed = 0x0001,
        Encrypted = 0x0002,
        Urgent = 0x0004,
        Fragmented = 0x0008
    };

    static constexpr size_t SIZE = 12;  // 4 + 2 + 4 + 2

    MessageHeader()
        : length(0), msgId(0), seq(0), flags(None) {}

    MessageHeader(uint16_t id, uint32_t s = 0, uint16_t f = None)
        : length(0), msgId(id), seq(s), flags(f) {}

    /// Serialize into the buffer
    bool encode(uint8_t* buffer, size_t size) const {
        if (size < SIZE) {
            return false;
        }

        // Big-endian write
        buffer[0] = (length >> 24) & 0xFF;
        buffer[1] = (length >> 16) & 0xFF;
        buffer[2] = (length >> 8) & 0xFF;
        buffer[3] = length & 0xFF;

        buffer[4] = (msgId >> 8) & 0xFF;
        buffer[5] = msgId & 0xFF;

        buffer[6] = (seq >> 24) & 0xFF;
        buffer[7] = (seq >> 16) & 0xFF;
        buffer[8] = (seq >> 8) & 0xFF;
        buffer[9] = seq & 0xFF;

        buffer[10] = (flags >> 8) & 0xFF;
        buffer[11] = flags & 0xFF;

        return true;
    }

    /// Decode from the buffer
    bool decode(const uint8_t* buffer, size_t size) {
        if (size < SIZE) {
            return false;
        }

        length = (static_cast<uint32_t>(buffer[0]) << 24) |
                 (static_cast<uint32_t>(buffer[1]) << 16) |
                 (static_cast<uint32_t>(buffer[2]) << 8) |
                 static_cast<uint32_t>(buffer[3]);

        msgId = (static_cast<uint16_t>(buffer[4]) << 8) |
                static_cast<uint16_t>(buffer[5]);

        seq = (static_cast<uint32_t>(buffer[6]) << 24) |
              (static_cast<uint32_t>(buffer[7]) << 16) |
              (static_cast<uint32_t>(buffer[8]) << 8) |
              static_cast<uint32_t>(buffer[9]);

        flags = (static_cast<uint16_t>(buffer[10]) << 8) |
                static_cast<uint16_t>(buffer[11]);

        return true;
    }
};

/// Message interface
class IMessage {
public:
    virtual ~IMessage() = default;

    /// Get the message ID
    virtual uint16_t getMessageId() const = 0;

    /// Serialize
    virtual bool encode(std::vector<uint8_t>& buffer) const = 0;

    /// Deserialize
    virtual bool decode(const uint8_t* buffer, size_t length) = 0;

    /// Get the message name (for debugging)
    virtual const char* getMessageName() const = 0;
};

/// Message wrapper
template<typename T>
class MessageWrapper : public IMessage {
public:
    explicit MessageWrapper(const T& msg = T()) : message_(msg) {}

    T& get() { return message_; }
    const T& get() const { return message_; }

private:
    T message_;
};

/// Protobuf message wrapper
class ProtobufMessage : public IMessage {
public:
    explicit ProtobufMessage(std::unique_ptr<::google::protobuf::Message> message,
                            uint16_t msgId);

    uint16_t getMessageId() const override { return msgId_; }
    bool encode(std::vector<uint8_t>& buffer) const override;
    bool decode(const uint8_t* buffer, size_t length) override;
    const char* getMessageName() const override;

    ::google::protobuf::Message* getProtoMessage() { return protoMessage_.get(); }
    const ::google::protobuf::Message* getProtoMessage() const { return protoMessage_.get(); }

private:
    std::unique_ptr<::google::protobuf::Message> protoMessage_;
    uint16_t msgId_;
};

/// Raw byte message
class RawMessage : public IMessage {
public:
    RawMessage(uint16_t msgId, const void* data = nullptr, size_t length = 0);

    uint16_t getMessageId() const override { return msgId_; }
    bool encode(std::vector<uint8_t>& buffer) const override;
    bool decode(const uint8_t* buffer, size_t length) override;
    const char* getMessageName() const override { return "RawMessage"; }

    const std::vector<uint8_t>& getData() const { return data_; }
    std::vector<uint8_t>& getData() { return data_; }

private:
    uint16_t msgId_;
    std::vector<uint8_t> data_;
};

/// Message handler
using MessageHandler = std::function<void(std::shared_ptr<IMessage>)>;

/// Message codec
class MessageCodec {
public:
    MessageCodec();
    ~MessageCodec() = default;

    /// Register a message handler
    void registerHandler(uint16_t msgId, MessageHandler handler);

    /// Unregister a handler
    void unregisterHandler(uint16_t msgId);

    /// Encode a message (prepends the message header)
    bool encodeMessage(const IMessage& message, std::vector<uint8_t>& output,
                       uint32_t seq = 0, uint16_t flags = MessageHeader::None);

    /// Encode raw data (prepends the message header)
    bool encode(uint16_t msgId, const void* data, size_t length,
                std::vector<uint8_t>& output, uint32_t seq = 0,
                uint16_t flags = MessageHeader::None);

    /// Decode a data stream
    bool decode(const uint8_t* data, size_t length,
                std::vector<std::shared_ptr<IMessage>>& outMessages);

    /// Handle received data
    size_t handleReceivedData(const uint8_t* data, size_t length);

    /// Set the default message handler
    void setDefaultHandler(MessageHandler handler) {
        defaultHandler_ = handler;
    }

    /// Get the receive buffer
    utils::ByteLoopBuffer& getRecvBuffer() { return recvBuffer_; }

    /// Clear the receive buffer
    void clear() { recvBuffer_.clear(); }

    /// Set the next sequence number
    void setNextSequence(uint32_t seq) { nextSeq_ = seq; }

    /// Get the next sequence number
    uint32_t getNextSequence() const { return nextSeq_; }

    /// Allocate a sequence number
    uint32_t allocateSequence() { return nextSeq_++; }

private:
    std::unordered_map<uint16_t, MessageHandler> handlers_;
    MessageHandler defaultHandler_;
    utils::ByteLoopBuffer recvBuffer_;
    uint32_t nextSeq_;

    // Process a single complete message
    bool processCompleteMessage(const MessageHeader& header);
};

/// Message factory
class MessageFactory {
public:
    using Creator = std::function<std::shared_ptr<IMessage>()>;

    static MessageFactory& instance();

    /// Register a message creator
    void registerMessage(uint16_t msgId, Creator creator);

    /// Create a message
    std::shared_ptr<IMessage> createMessage(uint16_t msgId);

    /// Register a Protobuf message
    template<typename T>
    void registerProtobufMessage(uint16_t msgId) {
        registerMessage(msgId, [msgId]() {
            return std::make_shared<ProtobufMessage>(
                std::make_unique<T>(), msgId);
        });
    }

private:
    MessageFactory() = default;

    std::unordered_map<uint16_t, Creator> creators_;
};

} // namespace net
} // namespace apollo
