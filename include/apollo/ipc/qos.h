#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

// ChannelConfigEx/ChannelBuilderEx reference TransportType/ChannelMode/
// BackpressureStrategy/Channel, all defined in channel.h (not included
// before; qos.cpp never compiled standalone)
#include "apollo/ipc/channel.h"

namespace apollo {
namespace ipc {

//==============================================================================
// QoS policies
//==============================================================================

// message priority
enum class MessagePriority : uint8_t {
    Critical = 0,      // critical messages (system level)
    High = 1,          // high priority (game events)
    Normal = 2,        // normal priority (chat etc.)
    Low = 3,           // low priority (logs etc.)
    Background = 4     // background tasks
};

// reliability levels
enum class Reliability : uint8_t {
    AtMostOnce,        // at most once (loss allowed, fastest)
    AtLeastOnce,       // at least once (duplicates possible)
    ExactlyOnce        // exactly once (slowest, requires acks)
};

// delivery guarantees
enum class DeliveryGuarantee : uint8_t {
    Unordered,         // unordered (fastest)
    FIFO,              // first in first out
    Priority           // by priority
};

// combined QoS policy
struct QosPolicy {
    MessagePriority priority = MessagePriority::Normal;
    Reliability reliability = Reliability::AtLeastOnce;
    DeliveryGuarantee delivery = DeliveryGuarantee::FIFO;

    uint32_t ttlMs = 0;              // message time to live (0 = unlimited)
    bool persist = false;             // persist
    bool compress = false;            // compress
    uint32_t maxRetries = 3;          // max retry count
    uint32_t retryDelayMs = 100;      // retry delay
};

//==============================================================================
// Prioritized message
//==============================================================================

struct PrioritizedMessage {
    QosPolicy qos;
    uint64_t sequence;               // sequence number
    uint64_t timestamp;              // send timestamp (ms, steady_clock epoch)
    uint32_t retryCount;             // retry count
    std::vector<uint8_t> data;       // message payload

    // priority comparison (for priority queues)
    bool operator>(const PrioritizedMessage& other) const {
        if (static_cast<uint8_t>(qos.priority) !=
            static_cast<uint8_t>(other.qos.priority)) {
            return static_cast<uint8_t>(qos.priority) <
                   static_cast<uint8_t>(other.qos.priority);
        }
        return sequence > other.sequence;  // same priority: by sequence number
    }
};

//==============================================================================
// QoS manager
//==============================================================================

class QosManager {
public:
    struct Stats {
        uint64_t sentMessages = 0;
        uint64_t sentBytes = 0;
        uint64_t droppedMessages = 0;
        uint64_t retriedMessages = 0;
        uint64_t timeoutMessages = 0;
        uint64_t pendingMessages = 0;
    };

    QosManager();
    explicit QosManager(const QosPolicy& defaultPolicy);

    //======================================================================
    // Send path
    //======================================================================

    // send a message (applying QoS)
    bool send(std::vector<uint8_t> data, const QosPolicy& qos);

    // retry a message
    bool retry(uint64_t sequence);

    // cancel a message
    bool cancel(uint64_t sequence);

    //======================================================================
    // Receive path
    //======================================================================

    // acknowledge a message (for reliability)
    void acknowledge(uint64_t sequence);

    // reject a message
    void reject(uint64_t sequence);

    // get the next message to send
    bool getNext(PrioritizedMessage& msg);

    // check whether messages are pending
    bool hasPending() const;

    //======================================================================
    // Configuration
    //======================================================================

    void setDefaultPolicy(const QosPolicy& policy);
    QosPolicy getDefaultPolicy() const;

    void setMaxPending(size_t max);
    size_t getMaxPending() const;

    //======================================================================
    // Statistics
    //======================================================================

    Stats getStats() const;
    void resetStats();

    //======================================================================
    // Maintenance
    //======================================================================

    // clean up expired messages
    size_t cleanupExpired();

    // get the pending-queue size (by priority)
    size_t getQueueSize(MessagePriority priority) const;

private:
    // priority queues (one per priority level)
    struct PriorityQueue {
        std::priority_queue<PrioritizedMessage,
                           std::vector<PrioritizedMessage>,
                           std::greater<PrioritizedMessage>> queue;
        size_t maxSize = 1024;
    };

    PriorityQueue queues_[5];  // 5 priority levels
    QosPolicy defaultPolicy_;
    size_t maxPending_ = 10000;
    std::atomic<uint64_t> nextSequence_{1};

    // messages awaiting ack (for AtLeastOnce / ExactlyOnce)
    std::unordered_map<uint64_t, PrioritizedMessage> pendingAck_;
    // mutable: const query entry points such as hasPending/getStats must also
    // take the lock (previously non-mutable — a const method locking a
    // non-mutable mutex did not compile; the dormant code never compiled)
    mutable std::mutex mutex_;

    Stats stats_;
};

//==============================================================================
// Traffic control (Token Bucket algorithm)
//==============================================================================

class TokenBucket {
public:
    TokenBucket(size_t rate, size_t burst);

    // try to consume tokens
    bool tryConsume(size_t tokens);

    // consume tokens: timeoutMs==0 does not wait and fails immediately when
    // tokens are insufficient (the old else branch refill+yield spun forever
    // in a livelock pinning the core — audit P1#9)
    bool consume(size_t tokens, uint32_t timeoutMs = 0);

    // get currently available tokens
    size_t available() const;

    // set the rate
    void setRate(size_t rate);

    // reset
    void reset();

private:
    void refill();

    size_t rate_;           // tokens per second
    size_t burst_;          // max tokens
    std::atomic<size_t> tokens_;
    std::chrono::steady_clock::time_point lastRefill_;
};

//==============================================================================
// Message rate limiter
//==============================================================================

class RateLimiter {
public:
    // rate-limiting strategies
    enum class Algorithm {
        TokenBucket,       // token bucket (smoothed traffic)
        LeakyBucket,       // leaky bucket (constant rate)
        SlidingWindow,     // sliding window
        FixedWindow        // fixed window
    };

    static std::unique_ptr<RateLimiter> create(
        Algorithm algo,
        size_t rate,          // requests per second
        size_t burst = 0      // burst capacity
    );

    virtual ~RateLimiter() = default;

    // try to acquire a permit
    virtual bool tryAcquire(size_t permits = 1) = 0;

    // acquire a permit (blocking)
    virtual bool acquire(size_t permits = 1, uint32_t timeoutMs = 0) = 0;

    // get currently available permits
    virtual size_t available() const = 0;

    // reset
    virtual void reset() = 0;
};

//==============================================================================
// Priority rate limiter (high-priority messages are never throttled)
//==============================================================================

class PriorityRateLimiter {
public:
    PriorityRateLimiter();

    // set the rate per priority level
    void setRate(MessagePriority priority, size_t rate);
    void setBurst(MessagePriority priority, size_t burst);

    // try to send
    bool tryAcquire(MessagePriority priority, size_t permits = 1);

    // get the available count per priority
    size_t available(MessagePriority priority) const;

private:
    std::array<std::unique_ptr<RateLimiter>, 5> limiters_;
};

//==============================================================================
// Full channel configuration (with QoS)
//==============================================================================

struct ChannelConfigEx {
    // basic settings
    // values follow the actual enums in channel.h (the original
    // TransportType::Auto / ChannelMode::Bidirectional did not exist; the
    // dormant code never compiled)
    TransportType transport = TransportType::Tcp;
    ChannelMode mode = ChannelMode::Client;
    std::string name;
    std::string host = "localhost";
    uint16_t port = 0;
    std::string path;

    // buffers
    size_t sendBufferSize = 64 * 1024;
    size_t recvBufferSize = 64 * 1024;
    size_t maxMessageSize = 4 * 1024 * 1024;

    // backpressure
    BackpressureStrategy backpressure = BackpressureStrategy::Buffer;
    size_t lowWatermark = 32 * 1024;
    size_t highWatermark = 128 * 1024;

    // QoS
    QosPolicy defaultQos;
    bool enableQos = true;
    bool enablePriority = true;

    // traffic control
    bool enableRateLimit = false;
    size_t rateLimit = 0;        // 0 = unlimited

    // timeouts
    uint32_t connectTimeoutMs = 5000;
    uint32_t sendTimeoutMs = 3000;
    uint32_t recvTimeoutMs = 0;

    // performance
    bool enableNagle = true;
    bool enableKeepAlive = true;
};

//==============================================================================
// ChannelBuilderEx (with QoS support)
//==============================================================================

class ChannelBuilderEx {
public:
    ChannelBuilderEx();

    // basic settings
    ChannelBuilderEx& name(const std::string& name);
    ChannelBuilderEx& transport(TransportType type);
    ChannelBuilderEx& mode(ChannelMode mode);
    ChannelBuilderEx& address(const std::string& host, uint16_t port);
    ChannelBuilderEx& path(const std::string& path);

    // QoS settings
    ChannelBuilderEx& qos(const QosPolicy& policy);
    ChannelBuilderEx& priority(MessagePriority priority);
    ChannelBuilderEx& reliability(Reliability reliability);
    ChannelBuilderEx& delivery(DeliveryGuarantee delivery);
    ChannelBuilderEx& ttl(uint32_t ttlMs);
    ChannelBuilderEx& persist(bool enable);
    ChannelBuilderEx& maxRetries(uint32_t count);
    ChannelBuilderEx& retryDelay(uint32_t delayMs);

    // enable/disable QoS
    ChannelBuilderEx& enableQos(bool enable);
    ChannelBuilderEx& enablePriority(bool enable);

    // traffic control
    ChannelBuilderEx& rateLimit(size_t ratePerSecond);

    // backpressure
    ChannelBuilderEx& backpressure(BackpressureStrategy strategy);
    ChannelBuilderEx& watermarks(size_t low, size_t high);

    // build
    std::unique_ptr<Channel> build();
    std::unique_ptr<Channel> connect();

private:
    ChannelConfigEx config_;
};

//==============================================================================
// Convenience functions - create a channel with QoS
//==============================================================================

// create a highly reliable channel
inline std::unique_ptr<Channel> createReliableChannel(
    const std::string& name,
    Reliability reliability = Reliability::AtLeastOnce) {

    ChannelBuilderEx builder;
    builder.name(name)
           .reliability(reliability)
           .delivery(DeliveryGuarantee::FIFO)
           .maxRetries(5)
           .enableQos(true);
    return builder.build();
}

// create a low-latency channel (trading away reliability)
inline std::unique_ptr<Channel> createLowLatencyChannel(
    const std::string& name) {

    ChannelBuilderEx builder;
    builder.name(name)
           .transport(TransportType::SharedMemory)
           .reliability(Reliability::AtMostOnce)
           .delivery(DeliveryGuarantee::Unordered)
           .enableQos(false)
           .backpressure(BackpressureStrategy::Drop);
    return builder.build();
}

// create a game-server channel (balanced)
inline std::unique_ptr<Channel> createGameServerChannel(
    const std::string& name,
    TransportType transport = TransportType::SharedMemory) {

    ChannelBuilderEx builder;
    builder.name(name)
           .transport(transport)
           .mode(ChannelMode::Client)
           .priority(MessagePriority::High)
           .reliability(Reliability::AtLeastOnce)
           .delivery(DeliveryGuarantee::FIFO)
           .rateLimit(100000)        // 100k msg/s
           .watermarks(64 * 1024, 512 * 1024)
           .maxRetries(3);
    return builder.build();
}

} // namespace ipc
} // namespace apollo
