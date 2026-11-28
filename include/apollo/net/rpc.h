#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <string>
#include <vector>
#include <future>
#include <mutex>
#include <condition_variable>

namespace apollo {
namespace net {

class ISession;
class MessageCodec;

/// RPC message types
enum class RpcMsgType : uint8_t {
    Request = 1,
    Response = 2,
    Error = 3,
    OneWay = 4       // One-way call, no response needed
};

/// RPC error codes
enum class RpcErrorCode : int32_t {
    Success = 0,
    Timeout = -1,
    NotFound = -2,
    InvalidRequest = -3,
    InternalError = -4,
    ServiceUnavailable = -5,
    DeserializeFailed = -6,
    SerializeFailed = -7
};

/// RPC request header (network wire format)
struct RpcHeader {
    uint32_t requestId;      // Request ID
    uint16_t serviceId;      // Service ID
    uint16_t methodId;       // Method ID
    RpcMsgType type;         // Message type
    int32_t errorCode;       // Error code (responses only)

    static constexpr size_t SIZE = 4 + 2 + 2 + 1 + 4;

    RpcHeader()
        : requestId(0), serviceId(0), methodId(0), type(RpcMsgType::Request), errorCode(0) {}

    bool encode(uint8_t* buffer) const {
        uint8_t* p = buffer;

        // requestId (big-endian)
        *p++ = (requestId >> 24) & 0xFF;
        *p++ = (requestId >> 16) & 0xFF;
        *p++ = (requestId >> 8) & 0xFF;
        *p++ = requestId & 0xFF;

        // serviceId
        *p++ = (serviceId >> 8) & 0xFF;
        *p++ = serviceId & 0xFF;

        // methodId
        *p++ = (methodId >> 8) & 0xFF;
        *p++ = methodId & 0xFF;

        // type
        *p++ = static_cast<uint8_t>(type);

        // errorCode
        *p++ = (errorCode >> 24) & 0xFF;
        *p++ = (errorCode >> 16) & 0xFF;
        *p++ = (errorCode >> 8) & 0xFF;
        *p++ = errorCode & 0xFF;

        return true;
    }

    bool decode(const uint8_t* buffer) {
        const uint8_t* p = buffer;

        requestId = (static_cast<uint32_t>(p[0]) << 24) |
                     (static_cast<uint32_t>(p[1]) << 16) |
                     (static_cast<uint32_t>(p[2]) << 8) |
                     static_cast<uint32_t>(p[3]);
        p += 4;

        serviceId = (static_cast<uint16_t>(p[0]) << 8) |
                    static_cast<uint16_t>(p[1]);
        p += 2;

        methodId = (static_cast<uint16_t>(p[0]) << 8) |
                   static_cast<uint16_t>(p[1]);
        p += 2;

        type = static_cast<RpcMsgType>(p[0]);
        p += 1;

        errorCode = (static_cast<int32_t>(p[0]) << 24) |
                    (static_cast<int32_t>(p[1]) << 16) |
                    (static_cast<int32_t>(p[2]) << 8) |
                    static_cast<int32_t>(p[3]);

        return true;
    }
};

/// RPC method callback (raw-data version)
using RpcRawCallback = std::function<void(const uint8_t* data, size_t length)>;

/// RPC method handler
using RpcMethodHandler = std::function<void(const uint8_t* requestData, size_t requestLength,
                                           std::vector<uint8_t>& responseData)>;

/// RPC response waiter
class RpcResponseWaiter {
public:
    RpcResponseWaiter();

    /// Set the response
    void setResponse(const std::vector<uint8_t>& data, int32_t errorCode);

    /// Wait for a response
    bool wait(std::vector<uint8_t>& data, int32_t& errorCode, int timeoutMs);

    /// Cancel the wait
    void cancel();

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool ready_;
    std::vector<uint8_t> data_;
    int32_t errorCode_;
};

/// RPC server
class RpcServer {
public:
    RpcServer();
    ~RpcServer() = default;

    /// Register a service method
    void registerMethod(uint16_t serviceId, uint16_t methodId, RpcMethodHandler handler);

    /// Unregister a method
    void unregisterMethod(uint16_t serviceId, uint16_t methodId);

    /// Handle an RPC request
    bool handleRequest(const RpcHeader& header, const uint8_t* data, size_t length,
                       std::vector<uint8_t>& responseData, int32_t& errorCode);

    /// Check whether a method exists
    bool hasMethod(uint16_t serviceId, uint16_t methodId) const;

private:
    // Service-method key
    struct MethodKey {
        uint16_t serviceId;
        uint16_t methodId;

        bool operator==(const MethodKey& other) const {
            return serviceId == other.serviceId && methodId == other.methodId;
        }
    };

    struct MethodKeyHash {
        size_t operator()(const MethodKey& key) const {
            return (static_cast<size_t>(key.serviceId) << 16) | key.methodId;
        }
    };

    std::unordered_map<MethodKey, RpcMethodHandler, MethodKeyHash> handlers_;
    mutable std::mutex mutex_;
};

/// RPC client
class RpcClient {
public:
    RpcClient();
    ~RpcClient();

    /// Call an RPC method (synchronous)
    bool call(ISession* session, uint16_t serviceId, uint16_t methodId,
              const uint8_t* requestData, size_t requestLength,
              std::vector<uint8_t>& responseData, int32_t& errorCode,
              int timeoutMs = 5000);

    /// Call an RPC method (asynchronous)
    using AsyncCallback = std::function<void(const std::vector<uint8_t>& data, int32_t errorCode)>;

    void asyncCall(ISession* session, uint16_t serviceId, uint16_t methodId,
                   const uint8_t* requestData, size_t requestLength,
                   AsyncCallback callback);

    /// One-way call (does not wait for a response)
    bool oneWayCall(ISession* session, uint16_t serviceId, uint16_t methodId,
                    const uint8_t* requestData, size_t requestLength);

    /// Handle an RPC response
    void handleResponse(const RpcHeader& header, const uint8_t* data, size_t length);

    /// Clean up timed-out requests
    void cleanupTimeouts();

    /// Set the default timeout
    void setDefaultTimeout(int timeoutMs) { defaultTimeoutMs_ = timeoutMs; }

private:
    uint32_t nextRequestId_;
    int defaultTimeoutMs_;
    std::unordered_map<uint32_t, std::unique_ptr<RpcResponseWaiter>> pendingRequests_;
    std::unordered_map<uint32_t, AsyncCallback> asyncCallbacks_;
    std::mutex mutex_;
};

/// RPC manager (server + client integrated)
class RpcManager {
public:
    static RpcManager& instance();

    /// Initialize
    void initialize();

    /// Get the server
    RpcServer& getServer() { return server_; }

    /// Get the client
    RpcClient& getClient() { return client_; }

    /// Register a service method (convenience method)
    void registerMethod(uint16_t serviceId, uint16_t methodId, RpcMethodHandler handler) {
        server_.registerMethod(serviceId, methodId, handler);
    }

    /// Synchronous call (convenience method)
    bool call(ISession* session, uint16_t serviceId, uint16_t methodId,
              const uint8_t* requestData, size_t requestLength,
              std::vector<uint8_t>& responseData, int32_t& errorCode,
              int timeoutMs = 5000) {
        return client_.call(session, serviceId, methodId, requestData, requestLength,
                           responseData, errorCode, timeoutMs);
    }

    /// Handle a received RPC message
    void handleMessage(const uint8_t* data, size_t length, ISession* session);

private:
    RpcManager() = default;
    ~RpcManager() = default;

    RpcServer server_;
    RpcClient client_;
};

/// RPC helper functions
namespace RpcHelper {

/// Encode an RPC request
std::vector<uint8_t> encodeRequest(const RpcHeader& header, const uint8_t* data, size_t length);

/// Encode an RPC response
std::vector<uint8_t> encodeResponse(const RpcHeader& header, const uint8_t* data, size_t length);

/// Parse an RPC message header
bool parseHeader(const uint8_t* data, size_t length, RpcHeader& header);

} // namespace RpcHelper

} // namespace net
} // namespace apollo
