#pragma once

#include "apollo/net/connection.h"
#include <cstdint>
#include <memory>

namespace apollo {
namespace net {

/**
 * @brief Session lifecycle events
 */
enum class SessionEvent : int32_t {
    Established = 0,    ///< Connection established
    Terminated = 1,     ///< Connection dropped
    Error = 2           ///< An error occurred
};

/**
 * @brief Session termination reasons
 */
enum class TerminateReason : int32_t {
    None = 0,           ///< No reason
    UserClose = 1,      ///< Closed by the user
    RemoteClose = 2,    ///< Closed by the remote end
    Timeout = 3,        ///< Timed out
    Error = 4,          /// Caused by an error
    Shutdown = 5        ///< Server shutting down
};

/**
 * @brief Abstract session interface
 *
 * A session represents one logical connection between a client and the
 * server, and carries the application-layer protocol logic.
 */
class Session {
public:
    virtual ~Session() = default;

    /**
     * @brief Callback when the connection is established
     * @param connection Network connection
     */
    virtual void onEstablish(Connection* connection) = 0;

    /**
     * @brief Callback when the connection drops
     * @param reason Termination reason
     */
    virtual void onTerminate(TerminateReason reason) = 0;

    /**
     * @brief Callback when data arrives
     * @param data Data buffer
     * @param length Data length
     * @return Number of bytes consumed; 0 means the data is incomplete and more is needed
     */
    virtual uint32_t onRecv(const char* data, uint32_t length) = 0;

    /**
     * @brief Callback when an error occurs
     * @param errorCode Error code
     * @param errorMsg Error message
     */
    virtual void onError(int32_t errorCode, const char* errorMsg) = 0;

    /**
     * @brief Get the session ID
     */
    virtual uint64_t getSessionId() const = 0;

    /**
     * @brief Get the associated connection
     */
    virtual Connection* getConnection() const = 0;

    /**
     * @brief Set the associated connection
     */
    virtual void setConnection(Connection* connection) = 0;

    /**
     * @brief Send data
     */
    virtual int32_t send(const char* data, uint32_t length) {
        Connection* conn = getConnection();
        return conn ? conn->send(data, length) : -1;
    }

    /**
     * @brief Send data asynchronously
     */
    virtual bool sendAsync(const char* data, uint32_t length) {
        Connection* conn = getConnection();
        return conn ? conn->sendAsync(data, length) : false;
    }

    /**
     * @brief Disconnect
     */
    virtual void disconnect(const char* reason = nullptr) {
        Connection* conn = getConnection();
        if (conn) {
            conn->disconnect(reason);
        }
    }

    /**
     * @brief Check whether the session is active
     */
    virtual bool isActive() const = 0;

    /**
     * @brief Update the session heartbeat
     */
    virtual void updateHeartbeat() = 0;

    /**
     * @brief Get the last heartbeat time
     */
    virtual uint64_t getLastHeartbeat() const = 0;

    /**
     * @brief Check whether the session has timed out
     */
    virtual bool isTimeout(uint64_t currentTime, uint64_t timeoutMs) const = 0;
};

/**
 * @brief Session smart-pointer type
 */
using SessionPtr = std::shared_ptr<Session>;

} // namespace net
} // namespace apollo
