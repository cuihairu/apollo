#pragma once

#include "apollo/net/listener.h"
#include "apollo/net/connector.h"
#include "apollo/net/packet_parser.h"
#include <string>
#include <memory>
#include <unordered_map>

namespace apollo {
namespace net {

/**
 * @brief Network statistics
 */
struct NetworkStats {
    uint64_t totalConnections = 0;     ///< Total connections ever opened
    uint64_t currentConnections = 0;   ///< Current open connections
    uint64_t totalBytesSent = 0;       ///< Total bytes sent
    uint64_t totalBytesReceived = 0;   ///< Total bytes received
    uint64_t totalPacketsSent = 0;     ///< Total packets sent
    uint64_t totalPacketsReceived = 0; ///< Total packets received
    uint64_t acceptErrors = 0;         ///< Accept errors
    uint64_t readErrors = 0;           ///< Read errors
    uint64_t writeErrors = 0;          ///< Write errors
};

/**
 * @brief Network module configuration
 */
struct NetworkConfig {
    uint32_t maxConnections = 10000;       ///< Maximum connections
    uint32_t recvBufferSize = 8192;        ///< Receive buffer size
    uint32_t sendBufferSize = 8192;        ///< Send buffer size
    bool noDelay = true;                   ///< Disable Nagle's algorithm
    uint32_t workerThreads = 0;            ///< Worker thread count (0 = auto)
    uint32_t heartbeatIntervalMs = 30000;  ///< Heartbeat interval
    uint32_t connectionTimeoutMs = 120000; ///< Connection timeout
};

/**
 * @brief Network manager interface
 *
 * The unified entry point for the network layer; owns all Listeners
 * and Connectors.
 */
class NetworkManager {
public:
    virtual ~NetworkManager() = default;

    /**
     * @brief Initialize the network module
     * @param config Network configuration
     * @return Whether initialization succeeded
     */
    virtual bool initialize(const NetworkConfig& config = NetworkConfig()) = 0;

    /**
     * @brief Start the network module
     * @return Whether start succeeded
     */
    virtual bool start() = 0;

    /**
     * @brief Stop the network module
     */
    virtual void stop() = 0;

    /**
     * @brief Check whether the module is running
     */
    virtual bool isRunning() const = 0;

    /**
     * @brief Update network state (called every tick)
     */
    virtual void update() = 0;

    // ========== Listener management ==========

    /**
     * @brief Create a listener
     * @param name Listener name
     * @return Listener pointer; nullptr on failure
     */
    virtual ListenerPtr createListener(const std::string& name) = 0;

    /**
     * @brief Get a listener by name
     */
    virtual ListenerPtr getListener(const std::string& name) const = 0;

    /**
     * @brief Remove a listener
     * @return Whether removal succeeded
     */
    virtual bool removeListener(const std::string& name) = 0;

    /**
     * @brief Remove all listeners
     */
    virtual void removeAllListeners() = 0;

    // ========== Connector management ==========

    /**
     * @brief Create a connector
     * @param name Connector name
     * @return Connector pointer; nullptr on failure
     */
    virtual ConnectorPtr createConnector(const std::string& name) = 0;

    /**
     * @brief Get a connector by name
     */
    virtual ConnectorPtr getConnector(const std::string& name) const = 0;

    /**
     * @brief Remove a connector
     * @return Whether removal succeeded
     */
    virtual bool removeConnector(const std::string& name) = 0;

    /**
     * @brief Remove all connectors
     */
    virtual void removeAllConnectors() = 0;

    // ========== Global connection management ==========

    /**
     * @brief Get a connection by ID
     */
    virtual ConnectionPtr getConnection(uint64_t connectionId) const = 0;

    /**
     * @brief Disconnect a connection
     */
    virtual bool disconnectConnection(uint64_t connectionId, const char* reason = nullptr) = 0;

    /**
     * @brief Broadcast data to all connections
     * @param data Data buffer
     * @param length Data length
     * @param excludeIds List of connection IDs to exclude
     * @return Number of connections the data was sent to
     */
    virtual uint32_t broadcast(const char* data, uint32_t length,
                               const std::vector<uint64_t>& excludeIds = {}) = 0;

    // ========== Statistics ==========

    /**
     * @brief Get network statistics
     */
    virtual NetworkStats getStats() const = 0;

    /**
     * @brief Reset statistics counters
     */
    virtual void resetStats() = 0;

    /**
     * @brief Get the current configuration
     */
    virtual const NetworkConfig& getConfig() const = 0;
};

/**
 * @brief Network manager smart-pointer type
 */
using NetworkManagerPtr = std::shared_ptr<NetworkManager>;

} // namespace net
} // namespace apollo
