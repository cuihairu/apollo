#pragma once

#include "apollo/ipc/service_discovery.h"
#include <sqlite3.h>
#include <thread>
#include <atomic>
#include <unordered_map>
#include <condition_variable>
#include <mutex>

namespace apollo {
namespace ipc {

//==============================================================================
// SQLite service discovery implementation
//==============================================================================

class SQLiteServiceDiscovery : public IServiceDiscovery {
public:
    explicit SQLiteServiceDiscovery(const ServiceDiscoveryConfig& config = ServiceDiscoveryConfig{});
    ~SQLiteServiceDiscovery() override;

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
    // SQLite-specific methods
    //==========================================================================

    // Get the database connection
    sqlite3* getDb() const { return db_; }

    // Run a health check (purge expired services)
    void cleanupExpiredServices();

private:
    // Database initialization
    bool initDatabase();
    bool createTables();

    // Database operations
    bool insertService(const std::string& serviceName, const ServiceEndpoint& endpoint);
    bool updateHeartbeat(const std::string& serviceName, const std::string& id);
    bool deleteService(const std::string& serviceName, const std::string& id);
    ServiceEndpoint queryService(const std::string& serviceName, const std::string& id);

    // Background threads
    void heartbeatThreadFunc();
    void cleanupThreadFunc();
    void notifyWatchers(const DiscoveryEventInfo& event);

    // Member state
    ServiceDiscoveryConfig config_;
    sqlite3* db_ = nullptr;
    std::atomic<bool> running_{false};

    // Heartbeat thread
    std::thread heartbeatThread_;
    std::unordered_map<std::string, std::pair<std::string, ServiceEndpoint>> registeredServices_;
    std::mutex registeredMutex_;

    // Cleanup thread
    std::thread cleanupThread_;

    // Watch subscriptions
    struct Watcher {
        ServiceChangeCallback callback;
        std::thread notifyThread;
        std::atomic<bool> active{true};
        std::vector<ServiceEndpoint> lastEndpoints;
    };
    std::unordered_map<std::string, std::unique_ptr<Watcher>> watchers_;
    std::mutex watchersMutex_;

    // Load balancers
    struct LoadBalancerState {
        std::unique_ptr<ILoadBalancer> balancer;
        std::vector<ServiceEndpoint> endpoints;
        int64_t lastUpdate = 0;
    };
    mutable std::unordered_map<std::string, LoadBalancerState> balancers_;
    mutable std::mutex balancersMutex_;
};

//==============================================================================
// In-memory service discovery implementation (for tests)
//==============================================================================

class MemoryServiceDiscovery : public IServiceDiscovery {
public:
    MemoryServiceDiscovery();
    ~MemoryServiceDiscovery() override;

    std::vector<ServiceEndpoint> discover(const std::string& serviceName) override;
    void discoverAsync(const std::string& serviceName, ServiceListCallback callback) override;
    bool watch(const std::string& serviceName, ServiceChangeCallback callback) override;
    void unwatch(const std::string& serviceName) override;

    ServiceEndpoint selectOne(const std::string& serviceName,
                             LoadBalanceStrategy strategy = LoadBalanceStrategy::RoundRobin) override;

    bool registerService(const std::string& serviceName,
                        const ServiceEndpoint& endpoint) override;
    bool deregister(const std::string& serviceName,
                   const std::string& id) override;
    bool heartbeat(const std::string& serviceName,
                  const std::string& id) override;
    bool updateService(const std::string& serviceName,
                      const std::string& id,
                      const std::map<std::string, std::string>& metadata) override;

    bool start() override;
    void stop() override;
    bool isRunning() const override { return running_; }
    const ServiceDiscoveryConfig& getConfig() const override { return config_; }

    bool markUnhealthy(const std::string& serviceName, const std::string& id) override;
    bool markHealthy(const std::string& serviceName, const std::string& id) override;
    std::vector<std::string> getServiceNames() const override;

private:
    struct ServiceInfo {
        ServiceEndpoint endpoint;
        int64_t lastHeartbeat;
    };

    std::unordered_map<std::string, std::unordered_map<std::string, ServiceInfo>> services_;
    mutable std::shared_mutex servicesMutex_;

    std::unordered_map<std::string, ServiceChangeCallback> watchers_;
    std::mutex watchersMutex_;

    ServiceDiscoveryConfig config_;
    std::atomic<bool> running_{false};
    std::thread cleanupThread_;

    void cleanupThreadFunc();
    void notifyWatchers(const std::string& serviceName, const DiscoveryEventInfo& event);
};

} // namespace ipc
} // namespace apollo
