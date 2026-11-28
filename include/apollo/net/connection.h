#pragma once

#include <cstdint>
#include <string>
#include <memory>

namespace apollo {
namespace net {

/**
 * @brief Network connection state
 */
enum class ConnectionState : int32_t {
    Disconnected = 0,   ///< not connected
    Connecting = 1,     ///< connecting
    Connected = 2,      ///< connected
    Disconnecting = 3   ///< disconnecting
};

/**
 * @brief Abstract network connection interface
 *
 * Wraps the common TCP connection operations; may be implemented by
 * different network libraries:
 * - SSEngine/SDNet (IOCP/epoll)
 * - Boost.Asio
 * - libuv
 * - a custom network layer
 */
class Connection {
public:
    virtual ~Connection() = default;

    /**
     * @brief Check whether the connection is established
     */
    virtual bool isConnected() const = 0;

    /**
     * @brief Get the connection state
     */
    virtual ConnectionState getState() const = 0;

    /**
     * @brief Send data
     * @param data data buffer
     * @param length data length
     * @return bytes actually sent, -1 on failure
     */
    virtual int32_t send(const char* data, uint32_t length) = 0;

    /**
     * @brief Send data (buffered)
     * @param data data buffer
     * @param length data length
     * @return whether the data was queued for sending
     */
    virtual bool sendAsync(const char* data, uint32_t length) = 0;

    /**
     * @brief Disconnect
     * @param reason disconnect reason (optional)
     */
    virtual void disconnect(const char* reason = nullptr) = 0;

    /**
     * @brief Force-close the connection (without draining the send queue)
     */
    virtual void close() = 0;

    /**
     * @brief Get the remote address
     */
    virtual const std::string& getRemoteAddress() const = 0;

    /**
     * @brief Get the remote port
     */
    virtual uint16_t getRemotePort() const = 0;

    /**
     * @brief Get the local address
     */
    virtual const std::string& getLocalAddress() const = 0;

    /**
     * @brief Get the local port
     */
    virtual uint16_t getLocalPort() const = 0;

    /**
     * @brief Get the connection ID (assigned by the network layer)
     */
    virtual uint64_t getConnectionId() const = 0;

    /**
     * @brief Get the user data pointer
     */
    virtual void* getUserData() const = 0;

    /**
     * @brief Set the user data pointer
     */
    virtual void setUserData(void* data) = 0;

    /**
     * @brief Get the last active time (timestamp)
     */
    virtual uint64_t getLastActiveTime() const = 0;

    /**
     * @brief Get the connection establishment time (timestamp)
     */
    virtual uint64_t getConnectTime() const = 0;

    /**
     * @brief Get the number of bytes sent
     */
    virtual uint64_t getSentBytes() const = 0;

    /**
     * @brief Get the number of bytes received
     */
    virtual uint64_t getReceivedBytes() const = 0;
};

/**
 * @brief Connection smart pointer type
 */
using ConnectionPtr = std::shared_ptr<Connection>;

} // namespace net
} // namespace apollo
