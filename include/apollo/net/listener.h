#pragma once

#include "apollo/net/connection.h"
#include "apollo/net/session_factory.h"
#include "apollo/net/packet_parser.h"
#include <string>
#include <functional>

namespace apollo {
namespace net {

/**
 * @brief Listener event callbacks
 */
struct ListenerCallbacks {
    std::function<void(ConnectionPtr)> onAccept;          ///< a new connection was accepted
    std::function<void(uint64_t, const char*)> onDisconnect;  ///< a connection dropped
    std::function<void(int32_t, const char*)> onError;   ///< an error occurred

    ListenerCallbacks() = default;

    // Convenience constructor
    static ListenerCallbacks create(
        std::function<void(ConnectionPtr)> acceptCb = nullptr,
        std::function<void(uint64_t, const char*)> disconnectCb = nullptr,
        std::function<void(int32_t, const char*)> errorCb = nullptr
    ) {
        ListenerCallbacks cb;
        cb.onAccept = std::move(acceptCb);
        cb.onDisconnect = std::move(disconnectCb);
        cb.onError = std::move(errorCb);
        return cb;
    }
};

/**
 * @brief Abstract listener interface
 *
 * Listens on a given port and accepts incoming connections
 */
class Listener {
public:
    virtual ~Listener() = default;

    /**
     * @brief Start listening
     * @param ip IP address to listen on; empty string means INADDR_ANY
     * @param port port to listen on
     * @return success or not
     */
    virtual bool start(const std::string& ip, uint16_t port) = 0;

    /**
     * @brief Stop listening
     * @return success or not
     */
    virtual bool stop() = 0;

    /**
     * @brief Check whether listening is active
     */
    virtual bool isRunning() const = 0;

    /**
     * @brief Get the listen address
     */
    virtual const std::string& getListenAddress() const = 0;

    /**
     * @brief Get the listen port
     */
    virtual uint16_t getListenPort() const = 0;

    /**
     * @brief Get the current connection count
     */
    virtual uint32_t getConnectionCount() const = 0;

    /**
     * @brief Get the maximum connection count
     */
    virtual uint32_t getMaxConnections() const = 0;

    /**
     * @brief Set the maximum connection count
     */
    virtual void setMaxConnections(uint32_t maxConn) = 0;

    /**
     * @brief Set the session factory
     */
    virtual void setSessionFactory(SessionFactoryPtr factory) = 0;

    /**
     * @brief Set the packet parser
     */
    virtual void setPacketParser(PacketParserPtr parser) = 0;

    /**
     * @brief Set the event callbacks
     */
    virtual void setCallbacks(const ListenerCallbacks& callbacks) = 0;

    /**
     * @brief Disconnect a specific connection
     * @param connectionId connection ID
     * @param reason disconnect reason
     * @return success or not
     */
    virtual bool disconnectConnection(uint64_t connectionId, const char* reason = nullptr) = 0;

    /**
     * @brief Disconnect all connections
     * @param reason disconnect reason
     * @return the number of connections disconnected
     */
    virtual uint32_t disconnectAll(const char* reason = nullptr) = 0;

    /**
     * @brief Get a connection
     * @param connectionId connection ID
     * @return the connection pointer, or nullptr if absent
     */
    virtual ConnectionPtr getConnection(uint64_t connectionId) const = 0;

    /**
     * @brief Enable/disable the Nagle algorithm
     */
    virtual void setNoDelay(bool enable) = 0;

    /**
     * @brief Set the receive buffer size
     */
    virtual void setRecvBufferSize(int32_t size) = 0;

    /**
     * @brief Set the send buffer size
     */
    virtual void setSendBufferSize(int32_t size) = 0;
};

/**
 * @brief Listener smart-pointer type
 */
using ListenerPtr = std::shared_ptr<Listener>;

} // namespace net
} // namespace apollo
