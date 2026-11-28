#pragma once

#include <cstdint>
#include <functional>
#include <memory>

namespace apollo {
namespace net {

/**
 * @brief Packet parse result
 */
struct ParseResult {
    bool isValid;           ///< Whether this is a valid packet
    const char* data;       ///< Packet start position
    uint32_t length;        ///< Packet length

    /**
     * @brief Create a valid parse result
     */
    static ParseResult valid(const char* d, uint32_t len) {
        return {true, d, len};
    }

    /**
     * @brief Create an invalid result (more data needed)
     */
    static ParseResult invalid() {
        return {false, nullptr, 0};
    }

    /**
     * @brief Not enough data yet, more needed
     */
    static ParseResult needMore() {
        return {false, nullptr, 0};
    }
};

/**
 * @brief Packet handling callback
 *
 * @param sessionId Session ID
 * @param packet Packet start position
 * @param length Packet length
 */
using PacketHandler = std::function<void(uint64_t sessionId, const char* packet, uint32_t length)>;

/**
 * @brief Abstract packet parser interface
 *
 * Parses complete packets out of a binary byte stream, with support
 * for stuck-together packets / partial packets (TCP stream semantics).
 */
class PacketParser {
public:
    virtual ~PacketParser() = default;

    /**
     * @brief Parse a packet
     * @param data Received data buffer
     * @param length Buffer length
     * @return Parse result
     *
     * @note An invalid result means more data is needed;
     *       the network layer keeps buffering until a full
     *       packet can be parsed.
     */
    virtual ParseResult parse(const char* data, uint32_t length) = 0;

    /**
     * @brief Reset parser state
     */
    virtual void reset() = 0;

    /**
     * @brief Get the maximum packet size
     */
    virtual uint32_t getMaxPacketSize() const = 0;

    /**
     * @brief Get the packet header size
     */
    virtual uint32_t getHeaderSize() const = 0;

    /**
     * @brief Set the packet handler
     */
    virtual void setPacketHandler(PacketHandler handler) = 0;
};

/**
 * @brief Packet parser smart-pointer type
 */
using PacketParserPtr = std::shared_ptr<PacketParser>;

} // namespace net
} // namespace apollo
