#pragma once

#include "apollo/ipc/service_discovery.h"
#include <cstdint>
#include <cstring>
#include <algorithm>

namespace apollo {
namespace ipc {

//==============================================================================
// Supported transport types
//==============================================================================

enum class TransportType : uint8_t {
    Unknown     = 0,
    SharedMemory = 1,  // shared memory
    UnixSocket  = 2,  // Unix Domain Socket
    Tcp         = 3,  // TCP Socket
    Udp         = 4,  // UDP Socket
    Pipe        = 5,  // named pipe (Windows)
    File        = 6   // file mapping
};

// TransportType to string
inline const char* transportToString(TransportType type) {
    switch (type) {
        case TransportType::SharedMemory: return "shm";
        case TransportType::UnixSocket:  return "unix";
        case TransportType::Tcp: return "tcp";
        case TransportType::Udp: return "udp";
        case TransportType::Pipe: return "pipe";
        case TransportType::File: return "file";
        default: return "unknown";
    }
}

inline TransportType transportFromString(const std::string& str) {
    if (str == "shm") return TransportType::SharedMemory;
    if (str == "unix") return TransportType::UnixSocket;
    if (str == "tcp") return TransportType::Tcp;
    if (str == "udp") return TransportType::Udp;
    if (str == "pipe") return TransportType::Pipe;
    if (str == "file") return TransportType::File;
    return TransportType::Unknown;
}

// Transport-type bitmask (for combining several types)
enum class TransportMask : uint8_t {
    None          = 0b000000,
    SharedMemory  = 0b000001,
    UnixSocket    = 0b000010,
    Tcp           = 0b000100,
    Udp           = 0b001000,
    Pipe          = 0b010000,
    File          = 0b100000,
    All           = 0b111111
};

// Operator overloads
inline TransportMask operator|(TransportMask a, TransportMask b) {
    return static_cast<TransportMask>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

inline TransportMask operator&(TransportMask a, TransportMask b) {
    return static_cast<TransportMask>(static_cast<uint8_t>(a) & static_cast<uint8_t>(b));
}

inline bool hasTransport(TransportMask mask, TransportType type) {
    return (static_cast<uint8_t>(mask) & (1 << static_cast<uint8_t>(type))) != 0;
}

//==============================================================================
// Priority definitions (local first)
//==============================================================================

enum class EndpointPriority : uint8_t {
    SharedMemory  = 1,  // highest priority: same-process shared memory
    UnixSocket    = 2,  // same-host Unix socket
    LocalTcp       = 3,  // localhost TCP
    SameSubnet     = 4,  // same-subnet TCP
    CrossSubnet    = 5,  // cross-subnet TCP
    Remote         = 6   // remote
};

//==============================================================================
// Service-ID encoding (64-bit long, segmented)
//==============================================================================
/*
 * 64-bit service-ID layout:
 *
 * Bit 63-56 (8 bits):  data-center ID
 * Bit 55-48 (8 bits):  server/host ID
 * Bit 47-40 (8 bits):  process/service-type ID
 * Bit 39-32 (8 bits):  instance number
 * Bit 31-16 (16 bits): port number
 * Bit 15-0  (16 bits): sequence/checksum
 *
 * Example: 0x01 02 03 04 1F90 0001
 *          --  --  --  -- ---- ----
 *          DC  Host Type Inst Port Seq
 *
 * The ID supports quick checks of:
 * - whether the data center matches (Bit 63-56)
 * - whether the host matches (Bit 55-48)
 * - whether it is a local service (DC + Host both 0 means local)
 * - the port number (Bit 31-16)
 */

struct ServiceId {
    uint8_t  dataCenter = 0;   // data-center ID (0-255)
    uint8_t  host = 0;         // host ID (0-255, 0 means local)
    uint8_t  serviceType = 0;   // service-type ID
    uint8_t  instance = 0;      // instance number
    uint16_t port = 0;         // port number
    uint16_t sequence = 0;      // sequence number

    uint64_t toUint64() const {
        return (static_cast<uint64_t>(dataCenter) << 56) |
               (static_cast<uint64_t>(host) << 48) |
               (static_cast<uint64_t>(serviceType) << 40) |
               (static_cast<uint64_t>(instance) << 32) |
               (static_cast<uint64_t>(port) << 16) |
               sequence;
    }

    static ServiceId fromUint64(uint64_t value) {
        ServiceId id;
        id.dataCenter  = (value >> 56) & 0xFF;
        id.host        = (value >> 48) & 0xFF;
        id.serviceType = (value >> 40) & 0xFF;
        id.instance    = (value >> 32) & 0xFF;
        id.port        = (value >> 16) & 0xFFFF;
        id.sequence    = value & 0xFFFF;
        return id;
    }

    // Whether this is a local service
    bool isLocal() const {
        return dataCenter == 0 && host == 0;
    }

    // Get the priority
    EndpointPriority getPriority() const {
        if (isLocal()) {
            // Local services subdivide further by supported transport
            return EndpointPriority::LocalTcp;
        }
        return EndpointPriority::Remote;
    }

    // Generate the string form
    std::string toString() const {
        char buf[32];
        snprintf(buf, sizeof(buf), "%02X%02X%02X%02X%04X%04X",
                 dataCenter, host, serviceType, instance, port, sequence);
        return std::string(buf);
    }
};

//==============================================================================
// Extended endpoint address info (five-tuple)
//==============================================================================

struct EndpointAddress {
    // Source address (server)
    std::string serverHost;      // server address
    uint16_t serverPort = 0;     // server port

    // Target address (client, for reverse connections)
    std::string clientHost;
    uint16_t clientPort = 0;

    // Transport protocol
    std::string protocol = "tcp";  // tcp, udp, unix

    // Unix socket path
    std::string unixPath;

    // Shared-memory name
    std::string shmName;

    // Whether locally reachable
    bool isLocalAccessible(const std::string& localHost = "127.0.0.1") const {
        // 1. Shared memory: always local
        // 2. Unix socket: always local
        // 3. TCP: check whether localhost or 0.0.0.0
        if (protocol == "unix" || !shmName.empty()) return true;
        return serverHost == "127.0.0.1" ||
               serverHost == "localhost" ||
               serverHost == "0.0.0.0" ||
               serverHost == localHost;
    }

    // Get the connection string (for Channel)
    std::string getConnectionString() const {
        if (protocol == "unix") {
            return "unix://" + unixPath;
        }
        if (!shmName.empty()) {
            return "shm://" + shmName;
        }
        return serverHost + ":" + std::to_string(serverPort);
    }
};

//==============================================================================
// Extended service endpoint info
//==============================================================================

struct ServiceEndpointEx : public ServiceEndpoint {
    // Supported-transport bitmask
    TransportMask transportMask = TransportMask::Tcp;

    // Address info per transport type
    EndpointAddress shmAddress;      // shared-memory address
    EndpointAddress unixAddress;     // Unix socket address
    EndpointAddress tcpAddress;      // TCP address

    // Extended info
    std::string pid;                 // process ID (for validation)
    uint32_t startTime = 0;           // service start time

    // Deployment info
    std::string dataCenter;          // data center
    std::string rack;                // rack
    std::string host;                // host name
    uint8_t hostId = 0;              // host ID

    // Priority (computed)
    EndpointPriority priority = EndpointPriority::Remote;

    //==========================================================================
    // Generate an ID from a ServiceId
    //==========================================================================

    static std::string generateId(const ServiceId& sid) {
        return sid.toString();
    }

    static ServiceId parseId(const std::string& str) {
        uint64_t value = std::stoull(str, nullptr, 16);
        return ServiceId::fromUint64(value);
    }

    //==========================================================================
    // Get the best connection address (local first)
    //==========================================================================

    EndpointAddress getBestAddress(const std::string& localHost = "127.0.0.1") const {
        // Priority order
        // 1. Shared memory
        if (hasTransport(transportMask, TransportType::SharedMemory)) {
            // Check accessibility (same process or same host)
            if (shmAddress.isLocalAccessible(localHost)) {
                return shmAddress;
            }
        }

        // 2. Unix socket
        if (hasTransport(transportMask, TransportType::UnixSocket)) {
            if (unixAddress.isLocalAccessible(localHost)) {
                return unixAddress;
            }
        }

        // 3. Local TCP
        if (tcpAddress.isLocalAccessible(localHost)) {
            return tcpAddress;
        }

        // 4. Remote TCP
        return tcpAddress;
    }

    //==========================================================================
    // Get the address for a specific type
    //==========================================================================

    EndpointAddress getAddress(TransportType type) const {
        switch (type) {
            case TransportType::SharedMemory: return shmAddress;
            case TransportType::UnixSocket:    return unixAddress;
            case TransportType::Tcp:
            case TransportType::Udp:           return tcpAddress;
            default: return {};
        }
    }

    //==========================================================================
    // Whether a transport type is supported
    //==========================================================================

    bool supportsTransport(TransportType type) const {
        return hasTransport(transportMask, type);
    }

    //==========================================================================
    // Compute the local priority
    //==========================================================================

    void calculatePriority(const std::string& localDataCenter = "0",
                           const std::string& localHost = "0",
                           const std::string& localSubnet = "") {
        if (dataCenter == localDataCenter && host == localHost) {
            // Same host
            if (hasTransport(transportMask, TransportType::SharedMemory)) {
                priority = EndpointPriority::SharedMemory;
            } else if (hasTransport(transportMask, TransportType::UnixSocket)) {
                priority = EndpointPriority::UnixSocket;
            } else {
                priority = EndpointPriority::LocalTcp;
            }
        } else if (dataCenter == localDataCenter) {
            // Same data center
            priority = EndpointPriority::SameSubnet;
        } else {
            // Cross data center
            priority = EndpointPriority::CrossSubnet;
        }
    }

    //==========================================================================
    // Serialize / deserialize
    //==========================================================================

    // Convert to JSON (carrying all extended info)
    std::string toJsonEx() const;

    // Parse from JSON
    static ServiceEndpointEx fromJsonEx(const std::string& json);

    // Convert from a base ServiceEndpoint
    static ServiceEndpointEx fromBase(const ServiceEndpoint& base) {
        ServiceEndpointEx ex;
        ex.id = base.id;
        ex.host = base.host;
        ex.port = base.port;
        ex.protocol = base.protocol;
        ex.metadata = base.metadata;
        ex.lastHeartbeat = base.lastHeartbeat;
        ex.healthy = base.healthy;
        ex.weight = base.weight;
        return ex;
    }

    // Convert to a base ServiceEndpoint
    ServiceEndpoint toBase() const {
        ServiceEndpoint base;
        base.id = id;
        base.host = host;
        base.port = port;
        base.protocol = protocol;
        base.metadata = metadata;
        base.lastHeartbeat = lastHeartbeat;
        base.healthy = healthy;
        base.weight = weight;
        return base;
    }
};

//==============================================================================
// Local-first endpoint selector
//==============================================================================

class LocalFirstSelector {
public:
    // Configuration
    struct Config {
        std::string localDataCenter = "0";
        std::string localHost = "0";
        std::string localSubnet = "";
        bool preferSharedMemory = true;
        bool preferUnixSocket = true;
    };

    // No `= Config{}` default argument: an NSDMI class is unavailable as a
    // default argument in GCC while the enclosing class is incomplete
    // (compile error); the dual constructors are equivalent and portable
    // across compilers
    LocalFirstSelector()
        : config_() {}
    explicit LocalFirstSelector(const Config& config)
        : config_(config) {}

    // Select the best endpoint from a list
    ServiceEndpointEx select(const std::vector<ServiceEndpointEx>& endpoints) const;

    // Filter down to locally reachable endpoints
    std::vector<ServiceEndpointEx> filterLocal(const std::vector<ServiceEndpointEx>& endpoints) const;

    // Sort by priority
    std::vector<ServiceEndpointEx> sortByPriority(std::vector<ServiceEndpointEx> endpoints) const;

private:
    Config config_;
};

//==============================================================================
// Extended metadata fields on top of ServiceEndpoint
//==============================================================================

// Extended metadata key names
namespace MetaKeys {
    constexpr const char* TRANSPORTS = "transports";        // supported transports "shm|unix|tcp"
    constexpr const char* SHM_PATH = "shm_path";          // shared-memory path
    constexpr const char* UNIX_PATH = "unix_path";        // Unix socket path
    constexpr const char* DATA_CENTER = "datacenter";     // data center
    constexpr const char* RACK = "rack";                   // rack
    constexpr const char* HOST = "host";                   // host name
    constexpr const char* HOST_ID = "host_id";             // host ID
    constexpr const char* PID = "pid";                    // process ID
    constexpr const char* START_TIME = "start_time";       // start time
    constexpr const char* PRIORITY = "priority";           // priority
    constexpr const char* WEIGHT = "weight";               // weight
    constexpr const char* VERSION = "version";             // version
}

// Set transport types in metadata
inline void setTransports(ServiceEndpoint& endpoint, TransportMask mask) {
    std::vector<std::string> types;
    if (hasTransport(mask, TransportType::SharedMemory)) types.push_back("shm");
    if (hasTransport(mask, TransportType::UnixSocket)) types.push_back("unix");
    if (hasTransport(mask, TransportType::Tcp)) types.push_back("tcp");
    if (hasTransport(mask, TransportType::Udp)) types.push_back("udp");
    if (hasTransport(mask, TransportType::Pipe)) types.push_back("pipe");

    std::string value;
    for (size_t i = 0; i < types.size(); ++i) {
        if (i > 0) value += "|";
        value += types[i];
    }
    endpoint.metadata[MetaKeys::TRANSPORTS] = value;
}

// Read transport types from metadata
inline TransportMask parseTransports(const ServiceEndpoint& endpoint) {
    auto it = endpoint.metadata.find(MetaKeys::TRANSPORTS);
    if (it == endpoint.metadata.end()) return TransportMask::Tcp;

    TransportMask mask = TransportMask::None;
    std::string value = it->second;

    // Simple parsing
    if (value.find("shm") != std::string::npos)
        mask = mask | TransportMask::SharedMemory;
    if (value.find("unix") != std::string::npos)
        mask = mask | TransportMask::UnixSocket;
    if (value.find("tcp") != std::string::npos)
        mask = mask | TransportMask::Tcp;
    if (value.find("udp") != std::string::npos)
        mask = mask | TransportMask::Udp;
    if (value.find("pipe") != std::string::npos)
        mask = mask | TransportMask::Pipe;

    return mask;
}

} // namespace ipc
} // namespace apollo
