#pragma once

// Windows platform macro guards
#ifdef _WIN32
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifdef ERROR
        #undef ERROR
    #endif
#endif

#include "apollo/ipc/transport.h"
#include "apollo/ipc/service_endpoint_ex.h"  // For TransportType
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <future>
#include <vector>
#include <string>
#include <chrono>

namespace apollo {
namespace ipc {

//==============================================================================
// Forward declarations
//==============================================================================

class ITransport;
class Channel;
struct ChannelConfig;
enum class SendResult : uint8_t;
enum class TransportType : uint8_t;

//==============================================================================
// Backpressure strategy
//==============================================================================

enum class BackpressureStrategy : uint8_t {
    Drop,       // drop new messages
    Buffer,     // buffer all messages
    Block,      // block the sender
    Fail,       // return failure
    Signal      // raise a signal
};

//==============================================================================
// Backpressure config - dual watermarks (message count + byte size)
//==============================================================================

struct BackpressureConfig {
    BackpressureStrategy strategy = BackpressureStrategy::Buffer;

    // New: message-count-based watermarks (similar to Go channels)
    size_t lowMessageCount = 32;       // low watermark: 32 messages
    size_t highMessageCount = 128;     // high watermark: 128 messages
    size_t maxMessageCount = 256;      // max message count

    // New: byte-size-based watermarks (guards against OOM)
    size_t lowByteCount = 32 * 1024;   // low watermark: 32KB
    size_t highByteCount = 128 * 1024; // high watermark: 128KB
    size_t maxByteCount = 256 * 1024;  // max byte count

    // Blocking config
    uint32_t blockTimeoutMs = 30000;

    // Callbacks
    std::function<void()> onHighWatermark;
    std::function<void()> onLowWatermark;

    // Legacy compatibility: deprecated fields
    [[deprecated("Use lowMessageCount and lowByteCount instead")]]
    size_t lowWatermark = 32 * 1024;

    [[deprecated("Use highMessageCount and highByteCount instead")]]
    size_t highWatermark = 128 * 1024;

    [[deprecated("Use maxMessageCount and maxByteCount instead")]]
    size_t bufferSize = 256 * 1024;
};
//==============================================================================
// Backpressure manager - dual-watermark implementation
//==============================================================================

class BackpressureManager {
public:
    explicit BackpressureManager(const BackpressureConfig& config);
    ~BackpressureManager() = default;

    // Config
    const BackpressureConfig& getConfig() const { return config_; }
    void setConfig(const BackpressureConfig& config) { config_ = config; }

    // New: message count tracking
    void addMessage(size_t messageSize);
    void removeMessage(size_t messageSize);
    size_t getPendingCount() const { return pendingCount_.load(std::memory_order_acquire); }
    size_t getPendingSize() const { return pendingSize_.load(std::memory_order_acquire); }

    // Watermark checks - dual conditions
    bool isHighWatermark() const;
    bool isLowWatermark() const;

    // Send check
    bool canSend(size_t pendingSize) const;

    // Apply the backpressure strategy
    SendResult applyBackpressure(size_t messageSize);

    // Wait for available space
    bool waitForAvailable(size_t requiredSize, uint32_t timeoutMs);

    // Reset
    void reset();

private:
    void updateWatermark(size_t currentSize);

    BackpressureConfig config_;

    // New: message count counter
    std::atomic<size_t> pendingCount_{0};

    // Original: byte size counter
    std::atomic<size_t> pendingSize_{0};

    std::atomic<bool> highWatermarkTriggered_{false};
    mutable std::mutex mutex_;
    std::condition_variable cv_;
};
//==============================================================================
// Reconnect strategy
//==============================================================================

enum class ReconnectStrategy : uint8_t {
    FixedDelay,     // fixed delay
    ExponentialBackoff,  // exponential backoff
    LinearBackoff   // linear backoff
};

//==============================================================================
// Reconnect config
//==============================================================================

struct ReconnectConfig {
    bool enable = false;
    ReconnectStrategy strategy = ReconnectStrategy::ExponentialBackoff;
    uint32_t initialDelayMs = 1000;
    uint32_t maxDelayMs = 30000;
    int maxRetries = -1;  // -1 means unlimited retries
    uint32_t retryIntervalMs = 2000;

    // Heartbeat detection
    bool enableHeartbeat = false;
    uint32_t heartbeatIntervalMs = 30000;
    uint32_t heartbeatTimeoutMs = 5000;

    // Health check
    bool enableHealthCheck = false;
    uint32_t healthCheckIntervalMs = 60000;
    uint32_t healthCheckTimeoutMs = 5000;

    // Callbacks
    std::function<void()> onReconnecting;
    std::function<void()> onReconnected;
    std::function<void(int)> onReconnectFailed;
    std::function<void()> onGiveUp;
};
//==============================================================================
// Channel config
//==============================================================================

enum class ChannelMode : uint8_t {
    Client,
    Server
};

struct ChannelConfig {
    // Basic info
    std::string name;
    TransportType transport = TransportType::Tcp;
    ChannelMode mode = ChannelMode::Client;

    // Network config
    std::string host = "127.0.0.1";
    uint16_t port = 8080;
    std::string path;  // for Unix socket / shared memory

    // Buffer config
    size_t sendBufferSize = 64 * 1024;
    size_t recvBufferSize = 64 * 1024;
    size_t maxMessageSize = 16 * 1024 * 1024;
    size_t sharedMemorySize = 1024 * 1024;

    // Timeout config
    uint32_t connectTimeoutMs = 5000;
    uint32_t sendTimeoutMs = 5000;
    uint32_t recvTimeoutMs = 30000;

    // Backpressure config
    BackpressureConfig backpressure;

    // Reconnect config
    ReconnectConfig reconnect;

    // TCP options
    bool enableNagle = true;
    bool enableKeepAlive = true;
    uint32_t keepAliveIdleSec = 60;
    uint32_t keepAliveIntervalSec = 5;
    uint32_t keepAliveCount = 3;

    // Misc
    bool blocking = false;
};
//==============================================================================
// Channel state
//==============================================================================

enum class ChannelState : uint8_t {
    Disconnected,
    Connecting,
    Connected,
    Disconnecting,
    Error
};

inline const char* toString(ChannelState state) {
    switch (state) {
        case ChannelState::Disconnected: return "Disconnected";
        case ChannelState::Connecting: return "Connecting";
        case ChannelState::Connected: return "Connected";
        case ChannelState::Disconnecting: return "Disconnecting";
        case ChannelState::Error: return "Error";
        default: return "Unknown";
    }
}

//==============================================================================
// Message types
//==============================================================================

enum class MessageType : uint32_t {
    Text = 1,
    Binary = 2,
    Request = 3,
    Response = 4,
    Heartbeat = 5,
    Custom = 100
};
//==============================================================================
// Message base class
//==============================================================================

class Message {
public:
    virtual ~Message() = default;

    virtual MessageType getType() const = 0;
    virtual std::vector<uint8_t> serialize() const = 0;
    virtual bool deserialize(const std::vector<uint8_t>& data) = 0;
    virtual std::shared_ptr<Message> clone() const = 0;
};

//==============================================================================
// Text message
//==============================================================================

class TextMessage : public Message {
public:
    TextMessage() = default;
    explicit TextMessage(std::string text) : text_(std::move(text)) {}

    MessageType getType() const override { return MessageType::Text; }

    std::vector<uint8_t> serialize() const override {
        return std::vector<uint8_t>(text_.begin(), text_.end());
    }

    bool deserialize(const std::vector<uint8_t>& data) override {
        text_.assign(data.begin(), data.end());
        return true;
    }

    std::shared_ptr<Message> clone() const override {
        return std::make_shared<TextMessage>(text_);
    }

    const std::string& getText() const { return text_; }
    void setText(std::string text) { text_ = std::move(text); }

private:
    std::string text_;
};
//==============================================================================
// Binary message
//==============================================================================

class BinaryMessage : public Message {
public:
    BinaryMessage() = default;
    explicit BinaryMessage(std::vector<uint8_t> data) : data_(std::move(data)) {}

    MessageType getType() const override { return MessageType::Binary; }

    std::vector<uint8_t> serialize() const override {
        return data_;
    }

    bool deserialize(const std::vector<uint8_t>& data) override {
        data_ = data;
        return true;
    }

    std::shared_ptr<Message> clone() const override {
        return std::make_shared<BinaryMessage>(data_);
    }

    const std::vector<uint8_t>& getData() const { return data_; }
    void setData(std::vector<uint8_t> data) { data_ = std::move(data); }
    size_t getSize() const { return data_.size(); }

private:
    std::vector<uint8_t> data_;
};
//==============================================================================
// Send result
//==============================================================================

enum class SendResult : uint8_t {
    Success,
    Failed,
    TimedOut,
    Dropped,
    BufferFull,
    NotConnected
};

//==============================================================================
// Callback types
//==============================================================================

using MessageCallback = std::function<void(const Message&)>;
using StateCallback = std::function<void(ChannelState)>;
using ErrorCallback = std::function<void(const std::string&)>;
using CloseCallback = std::function<void()>;
using WatermarkCallback = std::function<void()>;
//==============================================================================
// Channel interface
//==============================================================================

class Channel : public std::enable_shared_from_this<Channel> {
public:
    virtual ~Channel() = default;

    // Factory methods
    static std::unique_ptr<Channel> create(const std::string& name, const ChannelConfig& config);
    static std::unique_ptr<Channel> createClient(const std::string& host, uint16_t port);
    static std::unique_ptr<Channel> createServer(const std::string& host, uint16_t port);

    // Connection management
    virtual bool connect() = 0;
    virtual void disconnect() = 0;
    virtual bool isConnected() const = 0;
    virtual ChannelState getState() const = 0;

    virtual bool bind() = 0;
    virtual bool listen() = 0;
    virtual std::unique_ptr<Channel> accept() = 0;

    // Sending messages
    virtual SendResult send(const Message& msg) = 0;
    virtual SendResult send(const BinaryMessage& msg) = 0;
    virtual SendResult send(const TextMessage& msg) = 0;
    virtual SendResult sendRaw(const void* data, size_t size) = 0;

    virtual void sendAsync(const Message& msg, std::function<void(SendResult)> callback) = 0;
    virtual SendResult trySend(const Message& msg) = 0;
    // Receiving messages
    virtual Message receive() = 0;
    virtual bool receive(Message& msg) = 0;
    virtual bool tryReceive(Message& msg) = 0;
    virtual void receiveAsync(std::function<void(Message)> callback) = 0;
    virtual bool receive(Message& msg, uint32_t timeoutMs) = 0;

    // Subscription mode
    virtual void subscribe(uint32_t msgType, MessageCallback callback) = 0;
    virtual void unsubscribe(uint32_t msgType) = 0;
    virtual void subscribeAll(MessageCallback callback) = 0;
    virtual void unsubscribeAll() = 0;

    virtual void startMessageLoop() = 0;
    virtual void stopMessageLoop() = 0;
    virtual bool isMessageLoopRunning() const = 0;

    // Request-Reply pattern
    virtual std::future<Message> request(const Message& req, uint32_t timeoutMs) = 0;
    virtual void setRequestHandler(std::function<Message(const Message&)> handler) = 0;
    // Backpressure control
    virtual void setBackpressureStrategy(BackpressureStrategy strategy) = 0;
    virtual BackpressureStrategy getBackpressureStrategy() const = 0;
    virtual bool isHighWatermark() const = 0;
    virtual bool isLowWatermark() const = 0;
    virtual size_t getPendingMessages() const = 0;
    virtual size_t getPendingBytes() const = 0;
    virtual void onHighWatermark(WatermarkCallback callback) = 0;
    virtual void onLowWatermark(WatermarkCallback callback) = 0;

    // Auto-reconnect
    virtual void enableAutoReconnect(bool enable) = 0;
    virtual bool isAutoReconnectEnabled() const = 0;
    virtual bool reconnect() = 0;
    virtual int getReconnectCount() const = 0;
    virtual int getRemainingRetries() const = 0;
    virtual uint32_t getNextReconnectDelay() const = 0;
    virtual void setReconnectConfig(const ReconnectConfig& config) = 0;
    virtual ReconnectConfig getReconnectConfig() const = 0;
    // Properties
    virtual std::string getName() const = 0;
    virtual TransportType getTransportType() const = 0;
    virtual ChannelMode getMode() const = 0;
    virtual ChannelConfig getConfig() const = 0;

    // Statistics
    virtual size_t getSentBytes() const = 0;
    virtual size_t getReceivedBytes() const = 0;
    virtual size_t getSentMessages() const = 0;
    virtual size_t getReceivedMessages() const = 0;
    virtual size_t getDroppedMessages() const = 0;

    // Event callbacks
    virtual void onStateChange(StateCallback callback) = 0;
    virtual void onError(ErrorCallback callback) = 0;
    virtual void onClose(CloseCallback callback) = 0;

    // Get the transport layer
    virtual ITransport* getTransport() const = 0;
};
//==============================================================================
// ChannelBuilder - fluent builder
//==============================================================================

class ChannelBuilder {
public:
    ChannelBuilder();
    ~ChannelBuilder() = default;

    // Basic info
    ChannelBuilder& name(const std::string& name);
    ChannelBuilder& transport(TransportType type);
    ChannelBuilder& mode(ChannelMode mode);

    // Network config
    ChannelBuilder& host(const std::string& host);
    ChannelBuilder& port(uint16_t port);
    ChannelBuilder& path(const std::string& path);

    // Buffer config
    ChannelBuilder& bufferSize(size_t size);
    ChannelBuilder& maxMessageSize(size_t size);
    ChannelBuilder& sharedMemorySize(size_t size);

    // Backpressure config
    ChannelBuilder& backpressure(BackpressureStrategy strategy);
    ChannelBuilder& watermarks(size_t low, size_t high);
    ChannelBuilder& bufferSize(size_t low, size_t high, size_t max);
    ChannelBuilder& blockTimeout(uint32_t ms);
    // Timeout config
    ChannelBuilder& connectTimeout(uint32_t ms);
    ChannelBuilder& sendTimeout(uint32_t ms);
    ChannelBuilder& recvTimeout(uint32_t ms);
    ChannelBuilder& blocking(bool enabled);
    ChannelBuilder& nagle(bool enabled);

    // Callbacks
    ChannelBuilder& onHighWatermark(std::function<void()> callback);
    ChannelBuilder& onLowWatermark(std::function<void()> callback);

    // Reconnect config
    ChannelBuilder& autoReconnect(bool enable);
    ChannelBuilder& reconnectStrategy(ReconnectStrategy strategy);
    ChannelBuilder& reconnectDelay(uint32_t initialMs, uint32_t maxMs);
    ChannelBuilder& maxRetries(int maxRetries);
    ChannelBuilder& heartbeat(uint32_t intervalMs, uint32_t timeoutMs);
    ChannelBuilder& healthCheck(uint32_t intervalMs, uint32_t timeoutMs);
    ChannelBuilder& onReconnecting(std::function<void()> callback);
    ChannelBuilder& onReconnected(std::function<void()> callback);
    ChannelBuilder& onReconnectFailed(std::function<void(int)> callback);
    ChannelBuilder& onGiveUp(std::function<void()> callback);
    // Build
    std::unique_ptr<Channel> build();
    std::unique_ptr<Channel> connect();

private:
    std::string name_;
    ChannelConfig config_;
};
//==============================================================================
// Convenience factory functions
//==============================================================================

inline std::unique_ptr<Channel> createTcpClient(const std::string& host, uint16_t port) {
    return Channel::createClient(host, port);
}

inline std::unique_ptr<Channel> createTcpServer(const std::string& host, uint16_t port) {
    return Channel::createServer(host, port);
}
//==============================================================================
// Helpers - SendResult to string
//==============================================================================

inline const char* toString(SendResult result) {
    switch (result) {
        case SendResult::Success: return "Success";
        case SendResult::Failed: return "Failed";
        case SendResult::TimedOut: return "TimedOut";
        case SendResult::Dropped: return "Dropped";
        case SendResult::BufferFull: return "BufferFull";
        case SendResult::NotConnected: return "NotConnected";
        default: return "Unknown";
    }
}
//==============================================================================
// Helpers - BackpressureStrategy to string
//==============================================================================

inline const char* toString(BackpressureStrategy strategy) {
    switch (strategy) {
        case BackpressureStrategy::Drop: return "Drop";
        case BackpressureStrategy::Buffer: return "Buffer";
        case BackpressureStrategy::Block: return "Block";
        case BackpressureStrategy::Fail: return "Fail";
        case BackpressureStrategy::Signal: return "Signal";
        default: return "Unknown";
    }
}

} // namespace ipc
} // namespace apollo

//==============================================================================
// Service discovery integration
//==============================================================================

#include "apollo/ipc/service_discovery.h"

// ChannelConfig extensions: service discovery config
// Add the following fields to ChannelConfig:
//
// std::string serviceName;                           // service name (for service discovery)
// std::shared_ptr<IServiceDiscovery> discovery;      // service discovery client
// LoadBalanceStrategy loadBalance;                  // load balancing strategy
// bool enableServiceDiscovery = false;              // whether to enable service discovery

// ChannelBuilder extension methods
/*
ChannelBuilder& serviceName(const std::string& name);
ChannelBuilder& discovery(std::shared_ptr<IServiceDiscovery> discovery);
ChannelBuilder& loadBalance(LoadBalanceStrategy strategy);
*/

// Usage example:
/*
// 1. Connect via service discovery
auto discovery = ServiceDiscoveryFactory::create(
    ServiceDiscoveryFactory::Type::SQLite,
    {.dbPath = "./services.db"}
);

auto channel = ChannelBuilder()
    .name("user-service-client")
    .serviceName("user-service")           // connect by service name instead of IP:Port
    .discovery(discovery)
    .loadBalance(LoadBalanceStrategy::RoundRobin)
    .connect();

// 2. Server-side service registration
auto serverDiscovery = ServiceDiscoveryFactory::create(
    ServiceDiscoveryFactory::Type::SQLite
);

serverDiscovery->start();

ServiceEndpoint endpoint;
endpoint.id = "user-service-1";
endpoint.host = "0.0.0.0";
endpoint.port = 8080;
endpoint.metadata = {{"version", "1.0.0"}, {"region", "us-east"}};

serverDiscovery->registerService("user-service", endpoint);

// 3. Use Redis service discovery
auto redisDiscovery = ServiceDiscoveryFactory::create(
    ServiceDiscoveryFactory::Type::Redis,
    {.redisHost = "localhost", .redisPort = 6379}
);

auto channel = ChannelBuilder()
    .serviceName("order-service")
    .discovery(redisDiscovery)
    .loadBalance(LoadBalanceStrategy::Weighted)
    .connect();
*/
