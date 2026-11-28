#pragma once

#include <string>
#include <vector>
#include <unordered_map>
#include <functional>
#include <memory>
#include <mutex>
#include <atomic>
#include <chrono>
#include <thread>

namespace apollo {
namespace core {

/// Server type
enum class ServerType : uint8_t {
    Unknown = 0,
    Login = 1,
    Gateway = 2,
    Game = 3,
    Battle = 4,
    Chat = 5,
    Social = 6,
    Match = 7,
    DBProxy = 8,
    World = 9,
    Cross = 10
};

/// Server status
enum class ServerStatus : uint8_t {
    Starting = 0,     // starting up
    Running = 1,      // running
    Stopping = 2,     // shutting down
    Maintenance = 3,  // under maintenance
    Offline = 4       // offline
};

/// Server node info
struct ServerNode {
    uint32_t id;              // server ID
    ServerType type;          // server type
    std::string name;         // server name
    std::string host;         // host address
    uint16_t port;            // port
    ServerStatus status;      // status
    uint32_t currentLoad;     // current load (0-100)
    uint32_t maxLoad;         // max load
    uint64_t startTime;       // start time (millisecond timestamp)
    uint64_t lastHeartbeat;   // last heartbeat time

    // Extra info
    std::unordered_map<std::string, std::string> metadata;

    ServerNode()
        : id(0), type(ServerType::Unknown), port(0)
        , status(ServerStatus::Offline)
        , currentLoad(0), maxLoad(1000)
        , startTime(0), lastHeartbeat(0) {}

    bool isAvailable() const {
        return status == ServerStatus::Running &&
               currentLoad < maxLoad;
    }

    float getLoadPercent() const {
        return maxLoad > 0 ? (currentLoad * 100.0f / maxLoad) : 0.0f;
    }
};

/// Service discovery config
struct ServiceDiscoveryConfig {
    uint32_t heartbeatIntervalMs = 5000;     // heartbeat interval
    uint32_t heartbeatTimeoutMs = 15000;     // heartbeat timeout
    bool enableAutoDiscovery = true;         // enable auto discovery
    std::string discoveryEndpoint;           // discovery service endpoint
};

/// Service discovery listener
class IServiceDiscoveryListener {
public:
    virtual ~IServiceDiscoveryListener() = default;

    /// Server came up
    virtual void onServerUp(const ServerNode&) {}

    /// Server went down
    virtual void onServerDown(const ServerNode&) {}

    /// Server status changed
    virtual void onServerStatusChanged(const ServerNode&, ServerStatus) {}

    /// Server load changed
    virtual void onServerLoadChanged(const ServerNode&, uint32_t) {}
};

/// Service discovery interface
class IServiceDiscovery {
public:
    virtual ~IServiceDiscovery() = default;

    /// Register a service
    virtual bool registerServer(const ServerNode& node) = 0;

    /// Unregister a service
    virtual bool unregisterServer(uint32_t serverId) = 0;

    /// Send a heartbeat
    virtual bool sendHeartbeat(uint32_t serverId) = 0;

    /// Update server load (optional)
    virtual bool updateLoad(uint32_t, uint32_t) { return false; }

    /// Update server status (optional)
    virtual bool updateStatus(uint32_t, ServerStatus) { return false; }

    /// Discover services (by type)
    virtual std::vector<ServerNode> discoverServers(ServerType type) = 0;

    /// Get a specific server
    virtual bool getServer(uint32_t serverId, ServerNode& node) = 0;

    /// Select the least loaded server
    virtual bool selectLeastLoaded(ServerType type, ServerNode& node) = 0;

    /// Pick an available server at random
    virtual bool selectRandom(ServerType type, ServerNode& node) = 0;

    /// Set the listener
    virtual void setListener(IServiceDiscoveryListener* listener) = 0;

    /// Start
    virtual bool start(const ServiceDiscoveryConfig& config) = 0;

    /// Stop
    virtual void stop() = 0;
};

/// Local service discovery implementation (in-memory store)
class LocalServiceDiscovery : public IServiceDiscovery {
public:
    LocalServiceDiscovery();
    ~LocalServiceDiscovery() override;

    // IServiceDiscovery implementation
    bool registerServer(const ServerNode& node) override;
    bool unregisterServer(uint32_t serverId) override;
    bool sendHeartbeat(uint32_t serverId) override;
    std::vector<ServerNode> discoverServers(ServerType type) override;
    bool getServer(uint32_t serverId, ServerNode& node) override;
    bool selectLeastLoaded(ServerType type, ServerNode& node) override;
    bool selectRandom(ServerType type, ServerNode& node) override;
    void setListener(IServiceDiscoveryListener* listener) override;
    bool start(const ServiceDiscoveryConfig& config) override;
    void stop() override;

    /// Update server load
    bool updateLoad(uint32_t serverId, uint32_t currentLoad) override;

    /// Update server status
    bool updateStatus(uint32_t serverId, ServerStatus status) override;

    /// Get all servers
    std::vector<ServerNode> getAllServers() const;

    /// Get server count
    size_t getServerCount() const;
    size_t getServerCount(ServerType type) const;

private:
    void heartbeatThread();
    void checkTimeouts();

    std::unordered_map<uint32_t, ServerNode> servers_;
    ServiceDiscoveryConfig config_;
    IServiceDiscoveryListener* listener_;
    std::atomic<bool> running_;
    std::thread heartbeatThread_;
    mutable std::mutex mutex_;
};

/// Service registrar (server side)
class ServiceRegistry {
public:
    static ServiceRegistry& instance();

    /// Register the current server
    bool registerSelf(const ServerNode& node);

    /// Unregister the current server
    bool unregisterSelf();

    /// Start heartbeats
    bool startHeartbeat();

    /// Stop heartbeats
    void stopHeartbeat();

    /// Update load
    void updateLoad(uint32_t currentLoad);

    /// Update status
    void updateStatus(ServerStatus status);

    /// Get the current node
    const ServerNode& getCurrentNode() const { return currentNode_; }

    /// Set the service discovery backend
    void setDiscovery(IServiceDiscovery* discovery);

private:
    ServiceRegistry();
    ~ServiceRegistry();

    void heartbeatLoop();

    ServerNode currentNode_;
    IServiceDiscovery* discovery_;
    std::atomic<bool> heartbeatRunning_;
    std::thread heartbeatThread_;
    std::mutex mutex_;
};

/// Service client (for discovering and connecting to services)
class ServiceClient {
public:
    ServiceClient(IServiceDiscovery* discovery);

    /// Get the game server list
    std::vector<ServerNode> getGameServers();

    /// Get the gateway server list
    std::vector<ServerNode> getGatewayServers();

    /// Connect to the least loaded game server
    bool connectToGameServer(std::function<bool(const ServerNode&)> connector);

    /// Connect to the least loaded gateway server
    bool connectToGateway(std::function<bool(const ServerNode&)> connector);

    /// Listen for server changes
    void setListener(IServiceDiscoveryListener* listener);

private:
    IServiceDiscovery* discovery_;
    IServiceDiscoveryListener* listener_;
};

/// Helper functions
namespace ServiceHelper {

/// Server type to string
const char* serverTypeToString(ServerType type);

/// String to server type
ServerType stringToServerType(const std::string& str);

/// Server status to string
const char* statusToString(ServerStatus status);

/// Create a default server node
ServerNode createDefaultNode(ServerType type, uint32_t id,
                            const std::string& host = "0.0.0.0",
                            uint16_t port = 0);

} // namespace ServiceHelper

} // namespace core
} // namespace apollo
