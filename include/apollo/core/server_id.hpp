#pragma once

#include <cstdint>
#include <string>
#include <functional>
#include "server_types.hpp"

namespace apollo::core {

/// Server ID class - 64-bit identifier
/// Layout: Region(16bit) | Group(16bit) | Type(16bit) | Instance(16bit)
class ServerId {
private:
    uint64_t id_ = 0;

public:
    constexpr ServerId() = default;
    constexpr explicit ServerId(uint64_t id) : id_(id) {}

    /// Create a ServerId
    static constexpr ServerId Create(uint16_t region, uint16_t group,
                                     uint16_t type, uint16_t instance) {
        return ServerId(
            (static_cast<uint64_t>(region) << 48) |
            (static_cast<uint64_t>(group) << 32) |
            (static_cast<uint64_t>(type) << 16) |
            static_cast<uint64_t>(instance)
        );
    }

    /// Create a ServerId (using the enum type)
    static constexpr ServerId Create(uint16_t region, uint16_t group,
                                     ServerType type, uint16_t instance) {
        return Create(region, group, static_cast<uint16_t>(type), instance);
    }

    /// Create from a string "1-2-6-1"
    static ServerId FromString(const std::string& str) {
        uint16_t r, g, t, i;
        if (sscanf(str.c_str(), "%hu-%hu-%hu-%hu", &r, &g, &t, &i) == 4) {
            return Create(r, g, t, i);
        }
        return ServerId{};
    }

    /// Get the region ID
    constexpr uint16_t GetRegion() const {
        return static_cast<uint16_t>(id_ >> 48);
    }

    /// Get the logical group ID
    constexpr uint16_t GetGroup() const {
        return static_cast<uint16_t>(id_ >> 32);
    }

    /// Get the numeric service type
    constexpr uint16_t GetTypeValue() const {
        return static_cast<uint16_t>(id_ >> 16);
    }

    /// Get the service type
    constexpr ServerType GetType() const {
        return static_cast<ServerType>(GetTypeValue());
    }

    /// Get the instance number
    constexpr uint16_t GetInstance() const {
        return static_cast<uint16_t>(id_);
    }

    /// Convert to uint64
    constexpr uint64_t ToUint64() const { return id_; }

    /// Convert to a string "1-2-6-1"
    std::string ToString() const {
        return std::to_string(GetRegion()) + "-" +
               std::to_string(GetGroup()) + "-" +
               std::to_string(GetTypeValue()) + "-" +
               std::to_string(GetInstance());
    }

    /// Get the full name "GameServer-6-1"
    std::string GetFullName() const {
        return std::string(GetServerTypeName(GetType())) +
               "-" + std::to_string(GetTypeValue()) +
               "-" + std::to_string(GetInstance());
    }

    /// Validity check
    constexpr explicit operator bool() const { return id_ != 0; }

    /// Matcher - checks a specific type
    constexpr bool MatchType(ServerType type) const {
        return GetType() == type;
    }

    /// Matcher - checks a specific region
    constexpr bool MatchRegion(uint16_t region) const {
        return GetRegion() == region;
    }

    /// Matcher - checks a specific group
    constexpr bool MatchGroup(uint16_t group) const {
        return GetGroup() == group;
    }

    /// Comparison operators
    constexpr bool operator==(const ServerId& other) const {
        return id_ == other.id_;
    }

    constexpr bool operator!=(const ServerId& other) const {
        return id_ != other.id_;
    }

    constexpr bool operator<(const ServerId& other) const {
        return id_ < other.id_;
    }

    constexpr bool operator>(const ServerId& other) const {
        return id_ > other.id_;
    }

    constexpr bool operator<=(const ServerId& other) const {
        return id_ <= other.id_;
    }

    constexpr bool operator>=(const ServerId& other) const {
        return id_ >= other.id_;
    }
};

/// ServerId hash functor (for unordered_map)
struct ServerIdHash {
    size_t operator()(const ServerId& id) const noexcept {
        return std::hash<uint64_t>{}(id.ToUint64());
    }
};

/// Server metadata stored in the registry
struct ServerMeta {
    ServerId id;                         // logical identity (stable, never changes)

    // === Runtime info (dynamic) ===
    std::string host;                     // machine IP or hostname
    uint16_t port = 0;                    // TCP listen port
    std::string unixSocketPath;           // Unix socket path (optional)
    uint32_t pid = 0;                     // process ID
    uint64_t startTime = 0;               // start time (Unix timestamp)
    std::string version;                  // version string

    // === Status info ===
    ServerStatus status = ServerStatus::OFFLINE;
    uint64_t lastHeartbeat = 0;           // last heartbeat time
    uint32_t load = 0;                    // load value (for load balancing)

    // === Capability flags ===
    bool supportsUnixSocket = false;      // whether Unix socket is supported
    bool supportsSharedMemory = false;    // whether shared memory is supported
    bool supportsWebsocket = false;       // whether WebSocket is supported

    ServerMeta() = default;
    ServerMeta(ServerId id) : id(id) {}
};

}  // namespace apollo::core
