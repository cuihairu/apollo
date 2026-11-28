/**
 * @file redis_service_discovery.cpp
 * @brief Redis service discovery implementation (based on RedisTemplate)
 */

#include "apollo/ipc/redis_service_discovery.h"
#include <sstream>
#include <algorithm>
#include <random>
#include <cstring>

namespace apollo {
namespace ipc {

//==============================================================================
// Helper functions: JSON serialization/deserialization
//==============================================================================

namespace {

// Simple JSON escaping
std::string jsonEscape(const std::string& str) {
    std::string result;
    for (char c : str) {
        switch (c) {
            case '"':  result += "\\\""; break;
            case '\\': result += "\\\\"; break;
            case '\n': result += "\\n"; break;
            case '\r': result += "\\r"; break;
            case '\t': result += "\\t"; break;
            default:
                if (c < 32) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
                    result += buf;
                } else {
                    result += c;
                }
        }
    }
    return result;
}

// metadata -> JSON
std::string metadataToJson(const std::map<std::string, std::string>& metadata) {
    if (metadata.empty()) return "{}";
    std::ostringstream oss;
    oss << "{";
    bool first = true;
    for (const auto& [k, v] : metadata) {
        if (!first) oss << ",";
        oss << "\"" << jsonEscape(k) << "\":\"" << jsonEscape(v) << "\"";
        first = false;
    }
    oss << "}";
    return oss.str();
}

// JSON -> metadata (simplified)
std::map<std::string, std::string> jsonToMetadata(const std::string& json) {
    std::map<std::string, std::string> result;
    if (json.empty() || json == "{}") return result;

    // Simplified parser; production should use nlohmann/json
    // TODO: full JSON parsing
    return result;
}

// DiscoveryEvent -> JSON
std::string eventToJson(const DiscoveryEventInfo& event) {
    std::ostringstream oss;
    oss << "{"
        << "\"type\":";
    switch (event.type) {
        case DiscoveryEvent::Added:    oss << "\"Added\""; break;
        case DiscoveryEvent::Removed:  oss << "\"Removed\""; break;
        case DiscoveryEvent::Updated:  oss << "\"Updated\""; break;
        case DiscoveryEvent::Healthy:  oss << "\"Healthy\""; break;
        case DiscoveryEvent::Unhealthy: oss << "\"Unhealthy\""; break;
    }
    oss << ","
        << "\"endpoint\":{"
        << "\"id\":\"" << event.endpoint.id << "\","
        << "\"host\":\"" << event.endpoint.host << "\","
        << "\"port\":" << event.endpoint.port << ","
        << "\"healthy\":" << (event.endpoint.healthy ? "true" : "false")
        << "},"
        << "\"timestamp\":" << event.timestamp
        << "}";
    return oss.str();
}

// JSON -> DiscoveryEventInfo (simplified)
DiscoveryEventInfo jsonToEvent(const std::string& json) {
    DiscoveryEventInfo info;
    // TODO: full JSON parsing
    return info;
}

} // anonymous namespace

//==============================================================================
// RedisServiceDiscovery implementation
//==============================================================================

RedisServiceDiscovery::RedisServiceDiscovery(apollo::net::redis::RedisTemplate redis)
    : redis_(std::move(redis)), ownsRedis_(false) {
}

RedisServiceDiscovery::RedisServiceDiscovery(const ServiceDiscoveryConfig& config)
    : config_(config), ownsRedis_(true) {
    // Create the RedisTemplate internally
    redis_.connect(config_.redisHost, config_.redisPort,
                  config_.redisPassword, config_.redisDb);
}

RedisServiceDiscovery::~RedisServiceDiscovery() {
    stop();
}

//==============================================================================
// Serialization/deserialization
//==============================================================================

std::map<std::string, std::string> RedisServiceDiscovery::endpointToHash(
    const ServiceEndpoint& ep) const {

    return {
        {"id", ep.id},
        {"host", ep.host},
        {"port", std::to_string(ep.port)},
        {"protocol", ep.protocol},
        {"weight", std::to_string(ep.weight)},
        {"healthy", ep.healthy ? "1" : "0"},
        {"lastHeartbeat", std::to_string(ep.lastHeartbeat)},
        {"metadata", metadataToJson(ep.metadata)}
    };
}

ServiceEndpoint RedisServiceDiscovery::hashToEndpoint(
    const std::map<std::string, std::string>& hash) const {

    ServiceEndpoint ep;

    auto it = hash.find("id");
    if (it != hash.end()) ep.id = it->second;

    it = hash.find("host");
    if (it != hash.end()) ep.host = it->second;

    it = hash.find("port");
    if (it != hash.end()) ep.port = static_cast<uint16_t>(std::stoi(it->second));

    it = hash.find("protocol");
    if (it != hash.end()) ep.protocol = it->second;

    it = hash.find("weight");
    if (it != hash.end()) ep.weight = std::stoi(it->second);

    it = hash.find("healthy");
    if (it != hash.end()) ep.healthy = (it->second == "1");

    it = hash.find("lastHeartbeat");
    if (it != hash.end()) ep.lastHeartbeat = std::stoll(it->second);

    it = hash.find("metadata");
    if (it != hash.end()) ep.metadata = jsonToMetadata(it->second);

    return ep;
}

std::string RedisServiceDiscovery::eventToJson(const DiscoveryEventInfo& event) const {
    return apollo::ipc::eventToJson(event);
}

DiscoveryEventInfo RedisServiceDiscovery::jsonToEvent(const std::string& json) const {
    return apollo::ipc::jsonToEvent(json);
}

//==============================================================================
// Lifecycle
//==============================================================================

bool RedisServiceDiscovery::start() {
    if (running_.load()) return true;

    if (!redis_.isConnected()) {
        return false;
    }

    running_.store(true);

    // Start the heartbeat thread
    heartbeatThread_ = std::thread(&RedisServiceDiscovery::heartbeatThreadFunc, this);

    return true;
}

void RedisServiceDiscovery::stop() {
    if (!running_.load()) return;

    running_.store(false);

    // Stop all watchers
    {
        std::lock_guard<std::mutex> lock(watchersMutex_);
        for (auto& [name, info] : watchers_) {
            if (info) {
                info->active = false;
                redis_.unsubscribe(changeChannel(name));

                if (info->subscribeThread.joinable()) {
                    info->subscribeThread.join();
                }
            }
        }
        watchers_.clear();
    }

    // Wait for the heartbeat thread
    if (heartbeatThread_.joinable()) {
        heartbeatThread_.join();
    }

    // Deregister all services
    {
        std::lock_guard<std::mutex> lock(registeredMutex_);
        for (const auto& [serviceName, endpoint] : registeredServices_) {
            deregister(serviceName, endpoint.id);
        }
        registeredServices_.clear();
    }

    // If we own Redis, disconnect
    if (ownsRedis_) {
        redis_.disconnect();
    }
}

//==============================================================================
// Service registration
//==============================================================================

bool RedisServiceDiscovery::registerService(const std::string& serviceName,
                                           const ServiceEndpoint& endpoint) {
    if (!redis_.isConnected()) return false;

    std::string id = endpoint.id.empty()
        ? generateServiceId(serviceName, endpoint.host, endpoint.port)
        : endpoint.id;

    ServiceEndpoint ep = endpoint;
    ep.id = id;
    ep.lastHeartbeat = currentTimeMs();

    // Record the registered service (for heartbeat)
    {
        std::lock_guard<std::mutex> lock(registeredMutex_);
        registeredServices_[serviceName] = ep;
    }

    std::string listKey = serviceListKey(serviceName);
    std::string detailKey = serviceDetailKey(serviceName, id);
    std::string hbKey = heartbeatKey(serviceName, id);
    std::string indexKey = servicesIndexKey();

    // 1. Add to the service list
    redis_.sAdd(listKey, id);

    // 2. Set the service details
    redis_.hmSet(detailKey, endpointToHash(ep));

    // 3. Set the heartbeat (with TTL)
    uint64_t ttlSec = (config_.heartbeatIntervalMs / 1000) + 5;
    redis_.pSetEx(hbKey, ttlSec * 1000, std::to_string(ep.lastHeartbeat));

    // 4. Add to the service-name index
    redis_.sAdd(indexKey, serviceName);

    // 5. Publish the event
    DiscoveryEventInfo event;
    event.type = DiscoveryEvent::Added;
    event.endpoint = ep;
    event.timestamp = ep.lastHeartbeat;

    redis_.publish(changeChannel(serviceName), eventToJson(event));

    return true;
}

bool RedisServiceDiscovery::deregister(const std::string& serviceName,
                                       const std::string& id) {
    if (!redis_.isConnected()) return false;

    std::string listKey = serviceListKey(serviceName);
    std::string detailKey = serviceDetailKey(serviceName, id);
    std::string hbKey = heartbeatKey(serviceName, id);

    // Delete in bulk
    redis_.sRem(listKey, id);
    redis_.del(detailKey);
    redis_.del(hbKey);

    // Check whether the service still has instances
    auto members = redis_.sMembers(listKey);
    if (members.empty()) {
        // No instances left: remove the service name from the index
        std::string indexKey = servicesIndexKey();
        redis_.sRem(indexKey, serviceName);
    }

    {
        std::lock_guard<std::mutex> lock(registeredMutex_);
        registeredServices_.erase(serviceName);
    }

    DiscoveryEventInfo event;
    event.type = DiscoveryEvent::Removed;
    event.endpoint.id = id;
    event.timestamp = currentTimeMs();

    redis_.publish(changeChannel(serviceName), eventToJson(event));

    return true;
}

bool RedisServiceDiscovery::heartbeat(const std::string& serviceName,
                                     const std::string& id) {
    if (!redis_.isConnected()) return false;

    int64_t now = currentTimeMs();
    std::string detailKey = serviceDetailKey(serviceName, id);
    std::string hbKey = heartbeatKey(serviceName, id);

    // Update the details
    redis_.hSet(detailKey, "lastHeartbeat", std::to_string(now));
    redis_.hSet(detailKey, "healthy", "1");

    // Refresh the heartbeat TTL
    uint64_t ttlSec = (config_.heartbeatIntervalMs / 1000) + 5;
    redis_.pSetEx(hbKey, ttlSec * 1000, std::to_string(now));

    return true;
}

bool RedisServiceDiscovery::updateService(const std::string& serviceName,
                                         const std::string& id,
                                         const std::map<std::string, std::string>& metadata) {
    if (!redis_.isConnected()) return false;

    std::string detailKey = serviceDetailKey(serviceName, id);
    redis_.hSet(detailKey, "metadata", metadataToJson(metadata));

    DiscoveryEventInfo event;
    event.type = DiscoveryEvent::Updated;
    event.endpoint.id = id;
    event.endpoint.metadata = metadata;
    event.timestamp = currentTimeMs();

    redis_.publish(changeChannel(serviceName), eventToJson(event));

    return true;
}

//==============================================================================
// Service discovery
//==============================================================================

std::vector<ServiceEndpoint> RedisServiceDiscovery::discover(const std::string& serviceName) {
    if (!redis_.isConnected()) return {};

    // Check the cache
    if (config_.enableCache) {
        std::lock_guard<std::mutex> lock(cacheMutex_);
        auto it = cache_.find(serviceName);
        if (it != cache_.end() && it->second.expiryTime > currentTimeMs()) {
            return it->second.endpoints;
        }
    }

    std::vector<ServiceEndpoint> endpoints;
    std::string listKey = serviceListKey(serviceName);

    // Get all service IDs
    auto ids = redis_.sMembers(listKey);

    // Get the details of each service
    for (const auto& id : ids) {
        std::string detailKey = serviceDetailKey(serviceName, id);

        // Check whether the heartbeat exists
        std::string hbKey = heartbeatKey(serviceName, id);
        if (!redis_.exists(hbKey)) {
            continue;  // Heartbeat expired: skip
        }

        // Get the service details
        auto hash = redis_.hGetAll(detailKey);
        if (!hash.empty()) {
            auto ep = hashToEndpoint(hash);
            // Return only healthy services
            if (ep.healthy) {
                endpoints.push_back(ep);
            }
        }
    }

    // Update the cache
    if (config_.enableCache) {
        std::lock_guard<std::mutex> lock(cacheMutex_);
        CacheEntry entry;
        entry.endpoints = endpoints;
        entry.expiryTime = currentTimeMs() + config_.cacheTtlMs;
        cache_[serviceName] = entry;
    }

    return endpoints;
}

void RedisServiceDiscovery::discoverAsync(const std::string& serviceName,
                                         ServiceListCallback callback) {
    auto endpoints = discover(serviceName);
    if (callback) callback(endpoints);
}

ServiceEndpoint RedisServiceDiscovery::selectOne(const std::string& serviceName,
                                                 LoadBalanceStrategy strategy) {
    auto endpoints = discover(serviceName);
    if (endpoints.empty()) return {};

    // Get or create a load balancer
    std::lock_guard<std::mutex> lock(balancersMutex_);

    auto& state = balancers_[serviceName];
    int64_t now = currentTimeMs();

    if (!state.balancer || now - state.lastUpdate > config_.cacheTtlMs) {
        state.endpoints = endpoints;
        state.balancer = LoadBalancer::create(strategy, endpoints);
        state.lastUpdate = now;
    }

    return state.balancer->next();
}

//==============================================================================
// Watch subscription
//==============================================================================

bool RedisServiceDiscovery::watch(const std::string& serviceName,
                                 ServiceChangeCallback callback) {
    std::lock_guard<std::mutex> lock(watchersMutex_);

    if (watchers_.find(serviceName) != watchers_.end()) {
        return true;  // Already subscribed
    }

    auto info = std::make_unique<WatcherInfo>();
    info->callback = callback;
    info->active = true;
    info->serviceName = serviceName;

    // Start the subscription thread
    info->subscribeThread = std::thread([this, serviceName, infoPtr = info.get()]() {
        std::string channel = changeChannel(serviceName);

        redis_.subscribe(channel, [this, serviceName, infoPtr](const std::string& ch,
                                                                const std::string& msg) {
            if (!infoPtr->active.load() || ch != channel) return;

            // Parse the event
            auto event = jsonToEvent(msg);

            if (infoPtr->callback) {
                infoPtr->callback(event);
            }
        });
    });

    watchers_[serviceName] = std::move(info);
    return true;
}

void RedisServiceDiscovery::unwatch(const std::string& serviceName) {
    std::lock_guard<std::mutex> lock(watchersMutex_);

    auto it = watchers_.find(serviceName);
    if (it != watchers_.end()) {
        it->second->active = false;
        redis_.unsubscribe(changeChannel(serviceName));

        if (it->second->subscribeThread.joinable()) {
            it->second->subscribeThread.join();
        }

        watchers_.erase(it);
    }
}

void RedisServiceDiscovery::subscribeThreadFunc(const std::string& serviceName,
                                                ServiceChangeCallback callback) {
    // This function is no longer used; the logic lives in watch()
}

//==============================================================================
// Health checking
//==============================================================================

bool RedisServiceDiscovery::markUnhealthy(const std::string& serviceName,
                                          const std::string& id) {
    if (!redis_.isConnected()) return false;

    std::string detailKey = serviceDetailKey(serviceName, id);
    redis_.hSet(detailKey, "healthy", "0");

    return true;
}

bool RedisServiceDiscovery::markHealthy(const std::string& serviceName,
                                        const std::string& id) {
    if (!redis_.isConnected()) return false;

    std::string detailKey = serviceDetailKey(serviceName, id);
    redis_.hSet(detailKey, "healthy", "1");

    // Refresh the heartbeat
    int64_t now = currentTimeMs();
    std::string hbKey = heartbeatKey(serviceName, id);
    uint64_t ttlSec = (config_.heartbeatIntervalMs / 1000) + 5;
    redis_.pSetEx(hbKey, ttlSec * 1000, std::to_string(now));

    return true;
}

std::vector<std::string> RedisServiceDiscovery::getServiceNames() const {
    if (!redis_.isConnected()) return {};

    std::string indexKey = servicesIndexKey();
    return redis_.sMembers(indexKey);
}

//==============================================================================
// Background thread
//==============================================================================

void RedisServiceDiscovery::heartbeatThreadFunc() {
    while (running_.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(config_.heartbeatIntervalMs));

        std::lock_guard<std::mutex> lock(registeredMutex_);
        for (const auto& [serviceName, endpoint] : registeredServices_) {
            heartbeat(serviceName, endpoint.id);
        }
    }
}

} // namespace ipc
} // namespace apollo
