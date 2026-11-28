#pragma once

#include <string>
#include <vector>
#include <map>
#include <functional>
#include <memory>
#include <chrono>
#include <mutex>
#include <shared_mutex>
#include <atomic>
#include <unordered_map>
#include <random>

namespace apollo {
namespace ipc {

//==============================================================================
// Service endpoint info
//==============================================================================

struct ServiceEndpoint {
    std::string id;              // unique identifier
    std::string host;
    uint16_t port = 0;
    std::string protocol = "tcp";  // tcp, udp, unix
    std::map<std::string, std::string> metadata;  // custom metadata

    int64_t lastHeartbeat = 0;   // last heartbeat time (unix timestamp ms)
    bool healthy = true;
    int weight = 1;              // load-balancing weight

    // constructor
    ServiceEndpoint() = default;
    ServiceEndpoint(std::string id, std::string host, uint16_t port)
        : id(std::move(id)), host(std::move(host)), port(port) {}

    // serialize to JSON
    std::string toJson() const;

    // deserialize from JSON
    static ServiceEndpoint fromJson(const std::string& json);

    // get address string
    std::string address() const { return host + ":" + std::to_string(port); }

    // comparison operator
    bool operator==(const ServiceEndpoint& other) const {
        return id == other.id;
    }
};

//==============================================================================
// Service discovery events
//==============================================================================

enum class DiscoveryEvent : uint8_t {
    Added,      // new service online
    Removed,    // service offline
    Updated,    // metadata changed
    Healthy,    // back to healthy
    Unhealthy   // unhealthy
};

struct DiscoveryEventInfo {
    DiscoveryEvent type;
    ServiceEndpoint endpoint;
    int64_t timestamp;
};

//==============================================================================
// Load-balancing strategies
//==============================================================================

enum class LoadBalanceStrategy : uint8_t {
    RoundRobin,       // round robin
    Random,           // random
    LeastConnection,  // least connections
    Weighted,         // weighted random
    ConsistentHash,   // consistent hashing
    FirstAvailable,   // first available
    Priority          // by priority
};

//==============================================================================
// Service discovery configuration
//==============================================================================

struct ServiceDiscoveryConfig {
    // heartbeat settings
    uint32_t heartbeatIntervalMs = 10000;     // heartbeat interval
    uint32_t heartbeatTimeoutMs = 30000;      // heartbeat timeout
    uint32_t cleanupIntervalMs = 60000;       // expired-service cleanup interval

    // cache settings
    bool enableCache = true;
    uint32_t cacheTtlMs = 5000;               // local cache TTL

    // retry settings
    uint32_t maxRetries = 3;
    uint32_t retryDelayMs = 1000;

    // SQLite-specific settings
    std::string dbPath = "./services.db";

    // Redis-specific settings
    std::string redisHost = "127.0.0.1";
    uint16_t redisPort = 6379;
    std::string redisPassword;
    int redisDb = 0;
    uint32_t redisPoolSize = 10;
};

//==============================================================================
// Service callback types
//==============================================================================

using ServiceChangeCallback = std::function<void(const DiscoveryEventInfo&)>;
using ServiceListCallback = std::function<void(const std::vector<ServiceEndpoint>&)>;

//==============================================================================
// Service discovery abstract interface
//==============================================================================

class IServiceDiscovery {
public:
    virtual ~IServiceDiscovery() = default;

    //==========================================================================
    // Client interface: service discovery
    //==========================================================================

    // get service endpoint list synchronously
    virtual std::vector<ServiceEndpoint> discover(const std::string& serviceName) = 0;

    // get service endpoint list asynchronously
    virtual void discoverAsync(const std::string& serviceName, ServiceListCallback callback) = 0;

    // subscribe to service changes
    virtual bool watch(const std::string& serviceName, ServiceChangeCallback callback) = 0;

    // unsubscribe
    virtual void unwatch(const std::string& serviceName) = 0;

    // select one endpoint (with load balancing)
    virtual ServiceEndpoint selectOne(const std::string& serviceName,
                                     LoadBalanceStrategy strategy = LoadBalanceStrategy::RoundRobin) = 0;

    //==========================================================================
    // Server interface: service registration
    //==========================================================================

    // register a service
    virtual bool registerService(const std::string& serviceName,
                                const ServiceEndpoint& endpoint) = 0;

    // deregister a service
    virtual bool deregister(const std::string& serviceName,
                           const std::string& id) = 0;

    // send a heartbeat
    virtual bool heartbeat(const std::string& serviceName,
                          const std::string& id) = 0;

    // update service metadata
    virtual bool updateService(const std::string& serviceName,
                              const std::string& id,
                              const std::map<std::string, std::string>& metadata) = 0;

    //==========================================================================
    // Lifecycle
    //==========================================================================

    // start service discovery
    virtual bool start() = 0;

    // stop service discovery
    virtual void stop() = 0;

    // whether running
    virtual bool isRunning() const = 0;

    // get the configuration
    virtual const ServiceDiscoveryConfig& getConfig() const = 0;

    //==========================================================================
    // Health checks
    //==========================================================================

    // mark a service unhealthy
    virtual bool markUnhealthy(const std::string& serviceName,
                               const std::string& id) = 0;

    // mark a service healthy
    virtual bool markHealthy(const std::string& serviceName,
                             const std::string& id) = 0;

    // get all service names
    virtual std::vector<std::string> getServiceNames() const = 0;
};

//==============================================================================
// Service discovery factory
//==============================================================================

class ServiceDiscoveryFactory {
public:
    // creation types
    enum class Type : uint8_t {
        SQLite,    // lightweight local storage
        Redis,     // Redis storage hub
        Memory,    // in-memory storage (for tests)
        Consul,    // reserved
        Etcd,      // reserved
        Nacos      // reserved
    };

    // create a service discovery instance
    static std::unique_ptr<IServiceDiscovery> create(
        Type type,
        const ServiceDiscoveryConfig& config = ServiceDiscoveryConfig{}
    );

    // create from a config string (format: "sqlite:./services.db" or "redis:localhost:6379")
    static std::unique_ptr<IServiceDiscovery> createFromString(
        const std::string& connectionString,
        const ServiceDiscoveryConfig& config = ServiceDiscoveryConfig{}
    );

    // get the type name
    static const char* typeName(Type type);
    static Type typeFromName(const std::string& name);
};

//==============================================================================
// Load balancers
//==============================================================================

class LoadBalancer {
public:
    // select one endpoint
    static ServiceEndpoint select(
        const std::vector<ServiceEndpoint>& endpoints,
        LoadBalanceStrategy strategy,
        const std::string& key = ""  // key for consistent hashing
    );

    // create a stateful load balancer (round robin etc.)
    static std::unique_ptr<class ILoadBalancer> create(
        LoadBalanceStrategy strategy,
        const std::vector<ServiceEndpoint>& endpoints
    );
};

//==============================================================================
// Stateful load-balancer interface
//==============================================================================

class ILoadBalancer {
public:
    virtual ~ILoadBalancer() = default;

    // select the next endpoint
    virtual ServiceEndpoint next() = 0;

    // update the endpoint list
    virtual void updateEndpoints(const std::vector<ServiceEndpoint>& endpoints) = 0;

    // get the current strategy
    virtual LoadBalanceStrategy getStrategy() const = 0;
};

//==============================================================================
// Round-robin load balancer
//==============================================================================

class RoundRobinBalancer : public ILoadBalancer {
public:
    explicit RoundRobinBalancer(const std::vector<ServiceEndpoint>& endpoints);

    ServiceEndpoint next() override;
    void updateEndpoints(const std::vector<ServiceEndpoint>& endpoints) override;
    LoadBalanceStrategy getStrategy() const override { return LoadBalanceStrategy::RoundRobin; }

private:
    std::vector<ServiceEndpoint> endpoints_;
    size_t currentIndex_ = 0;
    mutable std::mutex mutex_;
};

//==============================================================================
// Random load balancer
//==============================================================================

class RandomBalancer : public ILoadBalancer {
public:
    explicit RandomBalancer(const std::vector<ServiceEndpoint>& endpoints);

    ServiceEndpoint next() override;
    void updateEndpoints(const std::vector<ServiceEndpoint>& endpoints) override;
    LoadBalanceStrategy getStrategy() const override { return LoadBalanceStrategy::Random; }

private:
    std::vector<ServiceEndpoint> endpoints_;
    mutable std::mutex mutex_;
    std::mt19937 rng_;
};

//==============================================================================
// Least-connections load balancer
//==============================================================================

class LeastConnectionBalancer : public ILoadBalancer {
public:
    explicit LeastConnectionBalancer(const std::vector<ServiceEndpoint>& endpoints);

    ServiceEndpoint next() override;
    void updateEndpoints(const std::vector<ServiceEndpoint>& endpoints) override;

    // record connection counts
    void increment(const std::string& id);
    void decrement(const std::string& id);

    LoadBalanceStrategy getStrategy() const override { return LoadBalanceStrategy::LeastConnection; }

private:
    struct EndpointWithConn {
        ServiceEndpoint endpoint;
        std::atomic<int> connections{0};
    };

    std::vector<std::shared_ptr<EndpointWithConn>> endpoints_;
    mutable std::shared_mutex mutex_;  // reader-writer lock
};

//==============================================================================
// Weighted-random load balancer
//==============================================================================

class WeightedRandomBalancer : public ILoadBalancer {
public:
    explicit WeightedRandomBalancer(const std::vector<ServiceEndpoint>& endpoints);

    ServiceEndpoint next() override;
    void updateEndpoints(const std::vector<ServiceEndpoint>& endpoints) override;
    LoadBalanceStrategy getStrategy() const override { return LoadBalanceStrategy::Weighted; }

private:
    std::vector<ServiceEndpoint> endpoints_;
    int totalWeight_ = 0;
    mutable std::mutex mutex_;

    void recalculateWeight();
};

//==============================================================================
// Consistent-hash load balancer
//==============================================================================

class ConsistentHashBalancer : public ILoadBalancer {
public:
    explicit ConsistentHashBalancer(const std::vector<ServiceEndpoint>& endpoints,
                                   uint32_t virtualNodes = 150);

    ServiceEndpoint next(const std::string& key);

    // ILoadBalancer interface (uses the default key)
    ServiceEndpoint next() override {
        return next(defaultKey_);
    }

    void updateEndpoints(const std::vector<ServiceEndpoint>& endpoints) override;
    LoadBalanceStrategy getStrategy() const override { return LoadBalanceStrategy::ConsistentHash; }

    // set the default key
    void setDefaultKey(const std::string& key) { defaultKey_ = key; }

private:
    struct HashNode {
        uint32_t hash;
        ServiceEndpoint endpoint;
    };

    std::vector<HashNode> ring_;
    uint32_t virtualNodes_;
    std::string defaultKey_;
    mutable std::mutex mutex_;

    void buildRing(const std::vector<ServiceEndpoint>& endpoints);
};

//==============================================================================
// Helper functions
//==============================================================================

// generate a unique service ID
inline std::string generateServiceId(const std::string& serviceName,
                                    const std::string& host,
                                    uint16_t port) {
    return serviceName + "@" + host + ":" + std::to_string(port);
}

// get the current timestamp (milliseconds)
inline int64_t currentTimeMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()
    ).count();
}

} // namespace ipc
} // namespace apollo
