#pragma once

#include "apollo/net/connection.h"
#include "apollo/net/packet_parser.h"
#include <string>
#include <functional>

namespace apollo {
namespace net {

/**
 * @brief Connector state
 */
enum class ConnectorState : int32_t {
    Stopped = 0,        ///< stopped
    Connecting = 1,     ///< connecting
    Connected = 2,      ///< connected
    Reconnecting = 3,   ///< reconnecting
    Failed = 4          ///< connection failed
};

/**
 * @brief Connector event callbacks
 */
struct ConnectorCallbacks {
    std::function<void(ConnectionPtr)> onConnected;           ///< connected
    std::function<void(const char*)> onDisconnected;          ///< disconnected
    std::function<void(int32_t, const char*)> onConnectFailed;///< connection failed

    ConnectorCallbacks() = default;

    // Convenience constructor
    static ConnectorCallbacks create(
        std::function<void(ConnectionPtr)> connectedCb = nullptr,
        std::function<void(const char*)> disconnectedCb = nullptr,
        std::function<void(int32_t, const char*)> failedCb = nullptr
    ) {
        ConnectorCallbacks cb;
        cb.onConnected = std::move(connectedCb);
        cb.onDisconnected = std::move(disconnectedCb);
        cb.onConnectFailed = std::move(failedCb);
        return cb;
    }
};

/**
 * @brief Connection configuration
 */
struct ConnectConfig {
    std::string host;           ///< target host
    uint16_t port = 0;          ///< target port
    uint32_t timeoutMs = 5000;  ///< connection timeout (ms)
    bool autoReconnect = false; ///< whether to reconnect automatically
    uint32_t maxRetries = 3;    ///< max retry count
    uint32_t retryIntervalMs = 1000;  ///< retry interval (ms)

    ConnectConfig() = default;

    ConnectConfig(std::string h, uint16_t p)
        : host(std::move(h)), port(p) {}
};

/**
 * @brief Abstract connector interface
 *
 * Responsible for actively initiating TCP connections
 */
class Connector {
public:
    virtual ~Connector() = default;

    /**
     * @brief Connect to the specified address
     * @param config connection configuration
     * @return 0 on success, negative error code otherwise
     */
    virtual int32_t connect(const ConnectConfig& config) = 0;

    /**
     * @brief Connect to the specified address (simplified version)
     */
    virtual int32_t connect(const std::string& host, uint16_t port) = 0;

    /**
     * @brief Reconnect
     * @return 0 on success, negative error code otherwise
     */
    virtual int32_t reconnect() = 0;

    /**
     * @brief Disconnect
     */
    virtual void disconnect() = 0;

    /**
     * @brief Stop the connector (release resources)
     */
    virtual void stop() = 0;

    /**
     * @brief Get the connection state
     */
    virtual ConnectorState getState() const = 0;

    /**
     * @brief Get the current connection
     */
    virtual ConnectionPtr getConnection() const = 0;

    /**
     * @brief Get the connection configuration
     */
    virtual const ConnectConfig& getConfig() const = 0;

    /**
     * @brief Update the connection configuration
     */
    virtual void updateConfig(const ConnectConfig& config) = 0;

    /**
     * @brief Set event callbacks
     */
    virtual void setCallbacks(const ConnectorCallbacks& callbacks) = 0;

    /**
     * @brief Set the packet parser
     */
    virtual void setPacketParser(PacketParserPtr parser) = 0;

    /**
     * @brief Check whether connected
     */
    virtual bool isConnected() const = 0;

    /**
     * @brief Check whether connecting
     */
    virtual bool isConnecting() const = 0;
};

/**
 * @brief Connector smart pointer type
 */
using ConnectorPtr = std::shared_ptr<Connector>;

} // namespace net
} // namespace apollo
