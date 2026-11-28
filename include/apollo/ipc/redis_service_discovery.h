#pragma once

#include "apollo/ipc/service_discovery.h"
#include "apollo/redis/redis_template.h"
#include <thread>
#include <atomic>
#include <unordered_map>
#include <condition_variable>
#include <mutex>

namespace apollo {
namespace ipc {

//==============================================================================
// Redis service discovery (based on RedisTemplate)
//==============================================================================

class RedisServiceDiscovery : public IServiceDiscovery {
public:
    // constructor: takes an externally created RedisTemplate
    explicit RedisServiceDiscovery(apollo::net::redis::RedisTemplate redis);

    // constructor: creates the RedisTemplate internally
    explicit RedisServiceDiscovery(const ServiceDiscoveryConfig& config = ServiceDiscoveryConfig{});

    ~RedisServiceDiscovery() override;

    //==========================================================================
    // Client interface: service discovery
    //==========================================================================

    std::vector<ServiceEndpoint> discover(const std::string& serviceName) override;
    void discoverAsync(const std::string& serviceName, ServiceListCallback callback) override;
    bool watch(const std::string& serviceName, ServiceChangeCallback callback) override;
    void unwatch(const std::string& serviceName) override;

    ServiceEndpoint selectOne(const std::string& serviceName,
                             LoadBalanceStrategy strategy = LoadBalanceStrategy::RoundRobin) override;

    //==========================================================================
    // Server interface: service registration
    //==========================================================================

    bool registerService(const std::string& serviceName,
                        const ServiceEndpoint& endpoint) override;
    bool deregister(const std::string& serviceName,
                   const std::string& id) override;
    bool heartbeat(const std::string& serviceName,
                  const std::string& id) override;
    bool updateService(const std::string& serviceName,
                      const std::string& id,
                      const std::map<std::string, std::string>& metadata) override;

    //==========================================================================
    // Lifecycle
    //==========================================================================

    bool start() override;
    void stop() override;
    bool isRunning() const override { return running_; }
    const ServiceDiscoveryConfig& getConfig() const override { return config_; }

    //==========================================================================
    // Health checks
    //==========================================================================

    bool markUnhealthy(const std::string& serviceName, const std::string& id) override;
    bool markHealthy(const std::string& serviceName, const std::string& id) override;
    std::vector<std::string> getServiceNames() const override;

    //==========================================================================
    // Redis-specific methods
    //==========================================================================

    // get a reference to the RedisTemplate
    apollo::net::redis::RedisTemplate& getRedis() { return redis_; }

    // set the key prefix
    void setKeyPrefix(const std::string& prefix) { keyPrefix_ = prefix; }

    // get the key prefix
    const std::string& getKeyPrefix() const { return keyPrefix_; }

private:
    //==========================================================================
    // Redis key generation
    //==========================================================================

    // service list: {prefix}:{service_name} -> SET
    std::string serviceListKey(const std::string& serviceName) const {
        return keyPrefix_ + ":" + serviceName;
    }

    // service details: {prefix}:{service_name}:{id} -> HASH
    std::string serviceDetailKey(const std::string& serviceName, const std::string& id) const {
        return keyPrefix_ + ":" + serviceName + ":" + id;
    }

    // heartbeat: {prefix}:{service_name}:{id}:heartbeat -> STRING (with TTL)
    std::string heartbeatKey(const std::string& serviceName, const std::string& id) const {
        return keyPrefix_ + ":" + serviceName + ":" + id + ":heartbeat";
    }

    // change notification: {prefix}:{service_name}:changes -> Pub/Sub Channel
    std::string changeChannel(const std::string& serviceName) const {
        return keyPrefix_ + ":" + serviceName + ":changes";
    }

    // service-name index: {prefix}:__services__ -> SET (all service names)
    std::string servicesIndexKey() const {
        return keyPrefix_ + ":__services__";
    }

    //==========================================================================
    // Serialization / deserialization
    //==========================================================================

    // endpoint to Hash (for HSET)
    std::map<std::string, std::string> endpointToHash(const ServiceEndpoint& ep) const;

    // Hash to endpoint (for HGETALL)
    ServiceEndpoint hashToEndpoint(const std::map<std::string, std::string>& hash) const;

    // event to JSON
    std::string eventToJson(const DiscoveryEventInfo& event) const;

    // JSON to event
    DiscoveryEventInfo jsonToEvent(const std::string& json) const;

    //==========================================================================
    // Background threads
    //==========================================================================

    void heartbeatThreadFunc();
    void subscribeThreadFunc(const std::string& serviceName, ServiceChangeCallback callback);

    //==========================================================================
    // Member variables
    //==========================================================================

    ServiceDiscoveryConfig config_;
    apollo::net::redis::RedisTemplate redis_;
    std::atomic<bool> running_{false};
    std::string keyPrefix_ = "apollo:services";
    bool ownsRedis_ = false;  // whether we own redis_

    // heartbeat thread
    std::thread heartbeatThread_;
    std::unordered_map<std::string, ServiceEndpoint> registeredServices_;
    std::mutex registeredMutex_;

    // watch subscriptions
    struct WatcherInfo {
        ServiceChangeCallback callback;
        std::thread subscribeThread;
        std::atomic<bool> active{true};
        std::string serviceName;
    };
    std::unordered_map<std::string, std::unique_ptr<WatcherInfo>> watchers_;
    std::mutex watchersMutex_;

    // load balancers
    struct LoadBalancerState {
        std::unique_ptr<ILoadBalancer> balancer;
        std::vector<ServiceEndpoint> endpoints;
        int64_t lastUpdate = 0;
    };
    mutable std::unordered_map<std::string, LoadBalancerState> balancers_;
    mutable std::mutex balancersMutex_;

    // local cache
    struct CacheEntry {
        std::vector<ServiceEndpoint> endpoints;
        int64_t expiryTime;
    };
    mutable std::unordered_map<std::string, CacheEntry> cache_;
    mutable std::mutex cacheMutex_;
};

//==============================================================================
// Redis data-structure design
//==============================================================================
/*
   Service registration:
   --------------------------------------------------
   Key: apollo:services:{service_name}
   Type: SET
   Members: {service_id1, service_id2, ...}

   Service details:
   --------------------------------------------------
   Key: apollo:services:{service_name}:{service_id}
   Type: HASH
   Fields:
     - id: "user-service-1"
     - host: "192.168.1.10"
     - port: "8080"
     - protocol: "tcp"
     - weight: "1"
     - healthy: "1"
     - metadata: "{\"version\":\"1.0\"}"
     - lastHeartbeat: "1234567890"

   Heartbeat (with TTL):
   --------------------------------------------------
   Key: apollo:services:{service_name}:{service_id}:heartbeat
   Type: STRING
   Value: timestamp
   TTL: heartbeatIntervalMs / 1000 + 5s
   (when the heartbeat expires the service is considered unhealthy)

   Service-change notification:
   --------------------------------------------------
   Channel: apollo:services:{service_name}:changes
   Message: JSON encoded DiscoveryEventInfo

   Service-name index:
   --------------------------------------------------
   Key: apollo:services:__services__
   Type: SET
   Members: {service_name1, service_name2, ...}
*/

} // namespace ipc
} // namespace apollo
