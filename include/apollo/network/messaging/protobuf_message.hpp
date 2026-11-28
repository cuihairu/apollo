#pragma once

#include "message.hpp"
#include <google/protobuf/message.h>
#include <google/protobuf/descriptor.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <cstring>
#include <string>
#include <unordered_map>
#include <memory>

namespace apollo::net {

/// Protobuf message base class
class ProtobufMessage : public Message {
public:
    using Ptr = std::shared_ptr<ProtobufMessage>;

    ProtobufMessage() = default;
    ~ProtobufMessage() override = default;

    /// Get the protobuf message
    virtual google::protobuf::Message* GetProtoMessage() = 0;
    virtual const google::protobuf::Message* GetProtoMessage() const = 0;

    /// Serialize into the buffer
    bool Serialize(Buffer& buffer) const override {
        const google::protobuf::Message* msg = GetProtoMessage();
        if (!msg) {
            return false;
        }

        // Compute the serialized length
        size_t size = msg->ByteSizeLong();
        if (size > 0xFFFFFF) {  // 16MB limit
            return false;
        }

        // Write the message header
        MessageHeader header;
        header.SetLength(static_cast<uint32_t>(size));
        header.SetType(GetType());

        buffer.Write(&header, sizeof(header));

        // Write the message body
        if (size > 0) {
            std::vector<uint8_t> data(size);
            if (!msg->SerializeToArray(data.data(), static_cast<int>(size))) {
                return false;
            }
            buffer.Write(data.data(), size);
        }

        return true;
    }

    /// Deserialize from the buffer
    bool Deserialize(Buffer& buffer) override {
        google::protobuf::Message* msg = GetProtoMessage();
        if (!msg) {
            return false;
        }

        // Read the message header
        MessageHeader header;
        if (buffer.Read(&header, sizeof(header)) != sizeof(header)) {
            return false;
        }

        // Validate the message type
        if (header.GetType() != GetType()) {
            return false;
        }

        // Read the message body
        uint32_t length = header.GetLength();
        if (length == 0) {
            return true;  // empty message
        }

        std::vector<uint8_t> data(length);
        if (buffer.Read(data.data(), length) != length) {
            return false;
        }

        return msg->ParseFromArray(data.data(), static_cast<int>(length));
    }
};

/// Template wrapper for any protobuf message
template<typename T>
class ProtobufMessageWrapper : public ProtobufMessage {
public:
    static_assert(std::is_base_of<google::protobuf::Message, T>::value,
                  "T must be a protobuf message");

    using Ptr = std::shared_ptr<ProtobufMessageWrapper<T>>;

    ProtobufMessageWrapper() = default;
    explicit ProtobufMessageWrapper(const T& msg) : message_(msg) {}
    explicit ProtobufMessageWrapper(T&& msg) : message_(std::move(msg)) {}

    uint32_t GetType() const override {
        // Use the hash of the message type name as the type ID
        static const uint32_t type = static_cast<uint32_t>(
            std::hash<std::string>{}(std::string(T::descriptor()->full_name())) & 0xFFu
        );
        return type;
    }

    std::shared_ptr<Message> Clone() const override {
        return std::make_shared<ProtobufMessageWrapper<T>>(*this);
    }

    google::protobuf::Message* GetProtoMessage() override {
        return &message_;
    }

    const google::protobuf::Message* GetProtoMessage() const override {
        return &message_;
    }

    /// Get the concrete message type
    T* GetTypedMessage() { return &message_; }
    const T* GetTypedMessage() const { return &message_; }

    /// Convenience constructor
    template<typename... Args>
    static Ptr Create(Args&&... args) {
        return std::make_shared<ProtobufMessageWrapper<T>>(std::forward<Args>(args)...);
    }

private:
    T message_;
};

/// Protobuf message factory
class ProtobufMessageFactory {
public:
    static ProtobufMessageFactory& Instance() {
        static ProtobufMessageFactory instance;
        return instance;
    }

    /// Register a message type
    template<typename T>
    void Register() {
        static_assert(std::is_base_of<google::protobuf::Message, T>::value,
                      "T must be a protobuf message");

        uint32_t type = static_cast<uint32_t>(
            std::hash<std::string>{}(std::string(T::descriptor()->full_name())) & 0xFFu
        );

        creators_[type] = []() -> Message::Ptr {
            return std::make_shared<ProtobufMessageWrapper<T>>();
        };

        names_[type] = std::string(T::descriptor()->full_name());
    }

    /// Create a message
    Message::Ptr Create(uint32_t msgType) {
        auto it = creators_.find(msgType);
        if (it != creators_.end()) {
            return it->second();
        }
        return nullptr;
    }

    /// Get a message type name
    std::string GetMessageName(uint32_t msgType) const {
        auto it = names_.find(msgType);
        if (it != names_.end()) {
            return it->second;
        }
        return "";
    }

    /// Get all registered message types
    std::vector<uint32_t> GetRegisteredTypes() const {
        std::vector<uint32_t> types;
        types.reserve(creators_.size());

        for (const auto& pair : creators_) {
            types.push_back(pair.first);
        }

        return types;
    }

private:
    std::unordered_map<uint32_t, std::function<Message::Ptr()>> creators_;
    std::unordered_map<uint32_t, std::string> names_;
};

/// Protobuf message codec
class ProtobufCodec {
public:
    /// Encode a message
    static bool Encode(const google::protobuf::Message& message,
                       uint32_t msgType,
                       Buffer& buffer) {
        size_t size = message.ByteSizeLong();
        if (size > 0xFFFFFF) {
            return false;
        }

        MessageHeader header;
        header.SetLength(static_cast<uint32_t>(size));
        header.SetType(msgType);

        buffer.Write(&header, sizeof(header));

        if (size > 0) {
            std::vector<uint8_t> data(size);
            if (!message.SerializeToArray(data.data(), static_cast<int>(size))) {
                return false;
            }
            buffer.Write(data.data(), size);
        }

        return true;
    }

    /// Decode a message
    static std::pair<uint32_t, std::vector<uint8_t>> Decode(Buffer& buffer) {
        MessageHeader header;
        if (buffer.GetReadableSize() < sizeof(header)) {
            return {0, {}};
        }

        std::memcpy(&header, buffer.Peek(), sizeof(header));

        uint32_t totalSize = sizeof(header) + header.GetLength();
        if (buffer.GetReadableSize() < totalSize) {
            return {0, {}};
        }

        buffer.Read(&header, sizeof(header));

        std::vector<uint8_t> data;
        if (header.GetLength() > 0) {
            data.resize(header.GetLength());
            buffer.Read(data.data(), header.GetLength());
        }

        return {header.GetType(), std::move(data)};
    }
};

/// Convenience macro: register a protobuf message
#define REGISTER_PROTOBUF_MESSAGE(MessageClass) \
    ProtobufMessageFactory::Instance().Register<MessageClass>()

/// Convenience macro: create a protobuf message
#define CREATE_PROTOBUF_MESSAGE(MessageClass) \
    std::make_shared<ProtobufMessageWrapper<MessageClass>>()

/// Convenience function: get a message type ID
template<typename T>
inline uint32_t GetMessageType() {
    static_assert(std::is_base_of<google::protobuf::Message, T>::value,
                  "T must be a protobuf message");
    return static_cast<uint32_t>(
        std::hash<std::string>{}(std::string(T::descriptor()->full_name())) & 0xFFu
    );
}

}  // namespace apollo::net
