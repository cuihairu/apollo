/**
 * @file message_codec.cpp
 * @brief Message codec implementation
 */

#include "apollo/net/message_codec.h"
#include <google/protobuf/message.h>
#include <algorithm>
#include <cstring>

namespace apollo {
namespace net {

//==============================================================================
// ProtobufMessage implementation
//==============================================================================

ProtobufMessage::ProtobufMessage(std::unique_ptr<::google::protobuf::Message> message,
                                 uint16_t msgId)
    : protoMessage_(std::move(message)), msgId_(msgId) {
}

bool ProtobufMessage::encode(std::vector<uint8_t>& buffer) const {
    if (!protoMessage_) {
        return false;
    }

    size_t size = protoMessage_->ByteSizeLong();
    buffer.resize(size);

    return protoMessage_->SerializeToArray(buffer.data(), static_cast<int>(size));
}

bool ProtobufMessage::decode(const uint8_t* buffer, size_t length) {
    if (!protoMessage_) {
        return false;
    }

    return protoMessage_->ParseFromArray(buffer, static_cast<int>(length));
}

const char* ProtobufMessage::getMessageName() const {
    if (protoMessage_) {
        // GetTypeName() may return std::string_view in newer protobuf versions,
        // so we materialize it into a stable thread-local buffer.
        static thread_local std::string typeName;
        typeName = std::string(protoMessage_->GetTypeName());
        return typeName.c_str();
    }
    return "ProtobufMessage";
}

//==============================================================================
// RawMessage implementation
//==============================================================================

RawMessage::RawMessage(uint16_t msgId, const void* data, size_t length)
    : msgId_(msgId) {
    if (data && length > 0) {
        data_.resize(length);
        std::memcpy(data_.data(), data, length);
    }
}

bool RawMessage::encode(std::vector<uint8_t>& buffer) const {
    buffer = data_;
    return true;
}

bool RawMessage::decode(const uint8_t* buffer, size_t length) {
    if (!buffer || length == 0) {
        return true;
    }

    data_.assign(buffer, buffer + length);
    return true;
}

//==============================================================================
// MessageCodec implementation
//==============================================================================

MessageCodec::MessageCodec()
    : recvBuffer_(64 * 1024)
    , nextSeq_(1) {
}

void MessageCodec::registerHandler(uint16_t msgId, MessageHandler handler) {
    handlers_[msgId] = handler;
}

void MessageCodec::unregisterHandler(uint16_t msgId) {
    handlers_.erase(msgId);
}

bool MessageCodec::encodeMessage(const IMessage& message, std::vector<uint8_t>& output,
                                  uint32_t seq, uint16_t flags) {
    // serialize the message body
    std::vector<uint8_t> body;
    if (!message.encode(body)) {
        return false;
    }

    // build the message header
    MessageHeader header;
    header.msgId = message.getMessageId();
    header.length = static_cast<uint32_t>(body.size());
    header.seq = seq;
    header.flags = flags;

    // allocate the output buffer
    output.resize(MessageHeader::SIZE + body.size());

    // encode the message header
    if (!header.encode(output.data(), output.size())) {
        return false;
    }

    // copy the message body
    if (!body.empty()) {
        std::memcpy(output.data() + MessageHeader::SIZE, body.data(), body.size());
    }

    return true;
}

bool MessageCodec::encode(uint16_t msgId, const void* data, size_t length,
                          std::vector<uint8_t>& output,
                          uint32_t seq, uint16_t flags) {
    // build the message header
    MessageHeader header(msgId, seq, flags);
    header.length = static_cast<uint32_t>(length);

    // allocate the output buffer
    output.resize(MessageHeader::SIZE + length);

    // encode the message header
    if (!header.encode(output.data(), output.size())) {
        return false;
    }

    // copy the message body
    if (data && length > 0) {
        std::memcpy(output.data() + MessageHeader::SIZE, data, length);
    }

    return true;
}

bool MessageCodec::decode(const uint8_t* data, size_t length,
                          std::vector<std::shared_ptr<IMessage>>& outMessages) {
    if (!data || length == 0) {
        return false;
    }

    // write into the receive buffer
    size_t written = recvBuffer_.write(data, length);
    if (written != length) {
        // buffer overflow
        recvBuffer_.clear();
        return false;
    }

    // process the messages in the buffer
    while (recvBuffer_.availableRead() >= MessageHeader::SIZE) {
        // Peek the message header
        uint8_t headerBytes[MessageHeader::SIZE];
        size_t peeked = recvBuffer_.peek(headerBytes, MessageHeader::SIZE);

        MessageHeader header;
        if (!header.decode(headerBytes, peeked)) {
            recvBuffer_.clear();
            return false;
        }

        // check the message length
        if (header.length > 10 * 1024 * 1024) {  // 10MB limit
            recvBuffer_.clear();
            return false;
        }

        size_t totalLength = MessageHeader::SIZE + header.length;

        // check whether the whole message has been received
        if (recvBuffer_.availableRead() < totalLength) {
            // incomplete data: wait for more
            break;
        }

        // skip the message header
        recvBuffer_.skip(MessageHeader::SIZE);

        // read the message body
        if (header.length > 0) {
            std::vector<uint8_t> body(header.length);
            recvBuffer_.read(body.data(), header.length);

            // create the message object
            auto message = std::make_shared<RawMessage>(header.msgId, body.data(), body.size());
            outMessages.push_back(message);

            // invoke the handler
            auto it = handlers_.find(header.msgId);
            if (it != handlers_.end()) {
                it->second(message);
            } else if (defaultHandler_) {
                defaultHandler_(message);
            }
        }
    }

    return true;
}

size_t MessageCodec::handleReceivedData(const uint8_t* data, size_t length) {
    if (!data || length == 0) {
        return 0;
    }

    std::vector<std::shared_ptr<IMessage>> messages;
    if (!decode(data, length, messages)) {
        return 0;
    }

    return messages.size();
}

bool MessageCodec::processCompleteMessage(const MessageHeader&) {
    // This method is called and handled inside decode.
    return true;
}

//==============================================================================
// MessageFactory implementation
//==============================================================================

MessageFactory& MessageFactory::instance() {
    static MessageFactory instance;
    return instance;
}

void MessageFactory::registerMessage(uint16_t msgId, Creator creator) {
    creators_[msgId] = creator;
}

std::shared_ptr<IMessage> MessageFactory::createMessage(uint16_t msgId) {
    auto it = creators_.find(msgId);
    if (it != creators_.end()) {
        return it->second();
    }
    return nullptr;
}

} // namespace net
} // namespace apollo
