/**
 * @file qos.cpp
 * @brief QoS manager and flow control implementation
 */

#include "apollo/ipc/qos.h"
#include <algorithm>
#include <unordered_set>

namespace apollo {
namespace ipc {

//==============================================================================
// QosManager implementation
//==============================================================================

QosManager::QosManager() = default;

QosManager::QosManager(const QosPolicy& defaultPolicy)
    : defaultPolicy_(defaultPolicy) {
}

bool QosManager::send(std::vector<uint8_t> data, const QosPolicy& qos) {
    std::lock_guard<std::mutex> lock(mutex_);

    uint64_t seq = nextSequence_++;

    PrioritizedMessage msg{
        .qos = qos,
        .sequence = seq,
        // Store milliseconds uniformly (audit P1#9: this used to hold the raw
        // steady_clock count -- nanoseconds on Linux, while cleanupExpired
        // built a time_point from it as milliseconds, so TTL never expired)
        .timestamp = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count()),
        .retryCount = 0,
        .data = std::move(data)
    };

    // Check queue size
    size_t idx = static_cast<size_t>(qos.priority);
    if (idx >= 5) idx = 2;  // Normal

    if (queues_[idx].queue.size() >= queues_[idx].maxSize) {
        // Decide whether to drop based on the reliability policy
        if (qos.reliability == Reliability::AtMostOnce) {
            stats_.droppedMessages++;
            return false;
        }

        // Try to drop a lower-priority message
        for (size_t i = 4; i > idx; --i) {
            if (!queues_[i].queue.empty()) {
                queues_[i].queue.pop();
                stats_.droppedMessages++;
                break;
            }
        }
    }

    queues_[idx].queue.push(msg);  // Copy into the queue: keep msg itself for pendingAck_ tracking and accounting
    stats_.sentMessages++;
    stats_.sentBytes += msg.data.size();
    stats_.pendingMessages++;

    // Messages that need acknowledgement go into the pending-ack map. The old
    // code used queue.top(), but top() is the highest-priority item in the whole
    // queue, not this message -- if a higher-priority message was enqueued
    // earlier, pendingAck_ tracked the wrong entry (observed: expiring a ttl=50
    // message also cleaned up a later ttl=0 message)
    if (qos.reliability == Reliability::AtLeastOnce ||
        qos.reliability == Reliability::ExactlyOnce) {
        pendingAck_[seq] = std::move(msg);
    }

    return true;
}

bool QosManager::retry(uint64_t sequence) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = pendingAck_.find(sequence);
    if (it == pendingAck_.end()) {
        return false;
    }

    auto& msg = it->second;
    if (msg.retryCount >= msg.qos.maxRetries) {
        pendingAck_.erase(it);
        stats_.droppedMessages++;
        return false;
    }

    msg.retryCount++;
    msg.timestamp = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());

    // Re-enqueue in the send queue
    size_t idx = static_cast<size_t>(msg.qos.priority);
    if (idx >= 5) idx = 2;
    queues_[idx].queue.push(std::move(msg));

    // pendingMessages is the total entry count across all priority queues:
    // getNext decrements by 1 per dequeue, so a retry re-enqueue must add +1,
    // otherwise the count underflows negative when the same message is dequeued
    // a second time
    // （audit P2）
    stats_.pendingMessages++;

    pendingAck_.erase(it);
    stats_.retriedMessages++;

    return true;
}

bool QosManager::cancel(uint64_t sequence) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = pendingAck_.find(sequence);
    if (it != pendingAck_.end()) {
        pendingAck_.erase(it);
        return true;
    }

    return false;
}

void QosManager::acknowledge(uint64_t sequence) {
    std::lock_guard<std::mutex> lock(mutex_);
    pendingAck_.erase(sequence);
}

void QosManager::reject(uint64_t sequence) {
    retry(sequence);
}

bool QosManager::getNext(PrioritizedMessage& msg) {
    std::lock_guard<std::mutex> lock(mutex_);

    // Search in priority order
    for (size_t i = 0; i < 5; ++i) {
        if (!queues_[i].queue.empty()) {
            msg = queues_[i].queue.top();
            queues_[i].queue.pop();
            stats_.pendingMessages--;
            return true;
        }
    }

    return false;
}

bool QosManager::hasPending() const {
    std::lock_guard<std::mutex> lock(mutex_);

    for (const auto& q : queues_) {
        if (!q.queue.empty()) {
            return true;
        }
    }

    return false;
}

void QosManager::setDefaultPolicy(const QosPolicy& policy) {
    std::lock_guard<std::mutex> lock(mutex_);
    defaultPolicy_ = policy;
}

QosPolicy QosManager::getDefaultPolicy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return defaultPolicy_;
}

void QosManager::setMaxPending(size_t max) {
    std::lock_guard<std::mutex> lock(mutex_);
    maxPending_ = max;
}

size_t QosManager::getMaxPending() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return maxPending_;
}

QosManager::Stats QosManager::getStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void QosManager::resetStats() {
    std::lock_guard<std::mutex> lock(mutex_);
    stats_ = Stats{};
}

size_t QosManager::cleanupExpired() {
    std::lock_guard<std::mutex> lock(mutex_);

    auto now = std::chrono::steady_clock::now();
    size_t cleaned = 0;

    // Clean up expired messages in the pending-ack map
    for (auto it = pendingAck_.begin(); it != pendingAck_.end();) {
        const auto& msg = it->second;

        if (msg.qos.ttlMs > 0) {
            auto sendTime = std::chrono::steady_clock::time_point(
                std::chrono::milliseconds(msg.timestamp));
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - sendTime).count();

            if (elapsed > static_cast<int64_t>(msg.qos.ttlMs)) {
                it = pendingAck_.erase(it);
                stats_.timeoutMessages++;
                cleaned++;
                continue;
            }
        }

        ++it;
    }

    return cleaned;
}

size_t QosManager::getQueueSize(MessagePriority priority) const {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t idx = static_cast<size_t>(priority);
    if (idx >= 5) idx = 2;
    return queues_[idx].queue.size();
}

//==============================================================================
// TokenBucket implementation
//==============================================================================

TokenBucket::TokenBucket(size_t rate, size_t burst)
    : rate_(rate)
    , burst_(burst)
    , tokens_(burst)
    , lastRefill_(std::chrono::steady_clock::now()) {
}

bool TokenBucket::tryConsume(size_t tokens) {
    refill();

    size_t current = tokens_.load(std::memory_order_relaxed);
    if (current < tokens) {
        return false;
    }

    size_t newval = current - tokens;
    while (!tokens_.compare_exchange_weak(current, newval,
        std::memory_order_release, std::memory_order_relaxed)) {
        if (current < tokens) {
            return false;
        }
    }

    return true;
}

bool TokenBucket::consume(size_t tokens, uint32_t timeoutMs) {
    // audit P1#9: timeoutMs==0 means "do not wait". The old else branch spun
    // forever with refill+yield when tokens were insufficient -- the default
    // RateLimiter::acquire path (timeoutMs=0) livelocked and saturated a core
    // when tokens ran out (especially with rate_==0, which never refills).
    if (tryConsume(tokens)) {
        return true;
    }
    if (timeoutMs == 0) {
        return false;
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

    while (!tryConsume(tokens)) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return false;  // Timed out
        }

        // Compute the wait time
        size_t current = tokens_.load(std::memory_order_relaxed);
        if (current < tokens) {
            // rate_==0 never refills tokens, so there is no wait time to
            // compute (the old expression divided by rate_ and raised SIGFPE);
            // sleep until the deadline and let the loop time out
            if (rate_ == 0) {
                std::this_thread::sleep_until(deadline);
                continue;
            }
            size_t needed = tokens - current;
            auto waitMs = static_cast<int>((needed * 1000 + rate_ - 1) / rate_);

            auto waitUntil = std::min(
                now + std::chrono::milliseconds(waitMs),
                deadline
            );

            std::this_thread::sleep_until(waitUntil);
        }
    }
    return true;
}

size_t TokenBucket::available() const {
    return tokens_.load(std::memory_order_relaxed);
}

void TokenBucket::setRate(size_t rate) {
    // The old code used lock_guard on a non-existent mutex_ member
    // (TokenBucket has no such member, so the sleeping code never compiled).
    // Concurrency here is handled by the atomic tokens_; rate_ is plain storage.
    rate_ = rate;
}

void TokenBucket::reset() {
    tokens_.store(burst_, std::memory_order_release);
    lastRefill_ = std::chrono::steady_clock::now();
}

void TokenBucket::refill() {
    auto now = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - lastRefill_).count();

    if (elapsed <= 0) {
        return;
    }

    // Compute how many tokens should be added
    size_t tokensToAdd = static_cast<size_t>(elapsed * rate_ / 1000);

    if (tokensToAdd > 0) {
        size_t oldval = tokens_.load(std::memory_order_relaxed);
        size_t newval = std::min(oldval + tokensToAdd, burst_);

        while (!tokens_.compare_exchange_weak(oldval, newval,
            std::memory_order_release, std::memory_order_relaxed)) {
            newval = std::min(oldval + tokensToAdd, burst_);
        }

        lastRefill_ = now;
    }
}

//==============================================================================
// RateLimiter implementation
//==============================================================================

class TokenBucketRateLimiter : public RateLimiter {
public:
    TokenBucketRateLimiter(size_t rate, size_t burst)
        : bucket_(rate, burst) {
    }

    bool tryAcquire(size_t permits = 1) override {
        return bucket_.tryConsume(permits);
    }

    bool acquire(size_t permits = 1, uint32_t timeoutMs = 0) override {
        // The old code returned `available() >= permits`: after successfully
        // consuming the last tokens, available fell just below permits, so a
        // success was reported as a failure. Report the consume result directly.
        return bucket_.consume(permits, timeoutMs);
    }

    size_t available() const override {
        return bucket_.available();
    }

    void reset() override {
        bucket_.reset();
    }

private:
    TokenBucket bucket_;
};

std::unique_ptr<RateLimiter> RateLimiter::create(
    Algorithm algo,
    size_t rate,
    size_t burst) {

    if (burst == 0) {
        burst = rate;
    }

    switch (algo) {
        case Algorithm::TokenBucket:
            return std::make_unique<TokenBucketRateLimiter>(rate, burst);

        // TODO: Implement other algorithms
        case Algorithm::LeakyBucket:
        case Algorithm::SlidingWindow:
        case Algorithm::FixedWindow:
        default:
            return std::make_unique<TokenBucketRateLimiter>(rate, burst);
    }
}

//==============================================================================
// PriorityRateLimiter implementation
//==============================================================================

PriorityRateLimiter::PriorityRateLimiter() {
    // Create a separate rate limiter per priority level
    // Higher priorities get more permissive limits
    limiters_[0] = RateLimiter::create(RateLimiter::Algorithm::TokenBucket, 10000, 10000);  // Critical
    limiters_[1] = RateLimiter::create(RateLimiter::Algorithm::TokenBucket, 5000, 5000);    // High
    limiters_[2] = RateLimiter::create(RateLimiter::Algorithm::TokenBucket, 1000, 2000);    // Normal
    limiters_[3] = RateLimiter::create(RateLimiter::Algorithm::TokenBucket, 500, 1000);    // Low
    limiters_[4] = RateLimiter::create(RateLimiter::Algorithm::TokenBucket, 100, 500);     // Background
}

void PriorityRateLimiter::setRate(MessagePriority priority, size_t rate) {
    size_t idx = static_cast<size_t>(priority);
    if (idx >= 5) idx = 2;
    limiters_[idx] = RateLimiter::create(RateLimiter::Algorithm::TokenBucket, rate, rate);
}

void PriorityRateLimiter::setBurst(MessagePriority priority, size_t burst) {
    size_t idx = static_cast<size_t>(priority);
    if (idx >= 5) idx = 2;
    // TODO: Support setting burst independently
}

bool PriorityRateLimiter::tryAcquire(MessagePriority priority, size_t permits) {
    size_t idx = static_cast<size_t>(priority);
    if (idx >= 5) idx = 2;
    return limiters_[idx]->tryAcquire(permits);
}

size_t PriorityRateLimiter::available(MessagePriority priority) const {
    size_t idx = static_cast<size_t>(priority);
    if (idx >= 5) idx = 2;
    return limiters_[idx]->available();
}

//==============================================================================
// ChannelBuilderEx implementation
//==============================================================================

ChannelBuilderEx::ChannelBuilderEx() = default;

ChannelBuilderEx& ChannelBuilderEx::name(const std::string& name) {
    config_.name = name;
    return *this;
}

ChannelBuilderEx& ChannelBuilderEx::transport(TransportType type) {
    config_.transport = type;
    return *this;
}

ChannelBuilderEx& ChannelBuilderEx::mode(ChannelMode mode) {
    config_.mode = mode;
    return *this;
}

ChannelBuilderEx& ChannelBuilderEx::address(const std::string& host, uint16_t port) {
    config_.host = host;
    config_.port = port;
    return *this;
}

ChannelBuilderEx& ChannelBuilderEx::path(const std::string& path) {
    config_.path = path;
    return *this;
}

ChannelBuilderEx& ChannelBuilderEx::qos(const QosPolicy& policy) {
    config_.defaultQos = policy;
    return *this;
}

ChannelBuilderEx& ChannelBuilderEx::priority(MessagePriority priority) {
    config_.defaultQos.priority = priority;
    return *this;
}

ChannelBuilderEx& ChannelBuilderEx::reliability(Reliability reliability) {
    config_.defaultQos.reliability = reliability;
    return *this;
}

ChannelBuilderEx& ChannelBuilderEx::delivery(DeliveryGuarantee delivery) {
    config_.defaultQos.delivery = delivery;
    return *this;
}

ChannelBuilderEx& ChannelBuilderEx::ttl(uint32_t ttlMs) {
    config_.defaultQos.ttlMs = ttlMs;
    return *this;
}

ChannelBuilderEx& ChannelBuilderEx::persist(bool enable) {
    config_.defaultQos.persist = enable;
    return *this;
}

ChannelBuilderEx& ChannelBuilderEx::maxRetries(uint32_t count) {
    config_.defaultQos.maxRetries = count;
    return *this;
}

ChannelBuilderEx& ChannelBuilderEx::retryDelay(uint32_t delayMs) {
    config_.defaultQos.retryDelayMs = delayMs;
    return *this;
}

ChannelBuilderEx& ChannelBuilderEx::enableQos(bool enable) {
    config_.enableQos = enable;
    return *this;
}

ChannelBuilderEx& ChannelBuilderEx::enablePriority(bool enable) {
    config_.enablePriority = enable;
    return *this;
}

ChannelBuilderEx& ChannelBuilderEx::rateLimit(size_t ratePerSecond) {
    config_.enableRateLimit = (ratePerSecond > 0);
    config_.rateLimit = ratePerSecond;
    return *this;
}

ChannelBuilderEx& ChannelBuilderEx::backpressure(BackpressureStrategy strategy) {
    config_.backpressure = strategy;
    return *this;
}

ChannelBuilderEx& ChannelBuilderEx::watermarks(size_t low, size_t high) {
    config_.lowWatermark = low;
    config_.highWatermark = high;
    return *this;
}

std::unique_ptr<Channel> ChannelBuilderEx::build() {
    // TODO: Actually create the Channel
    return nullptr;
}

std::unique_ptr<Channel> ChannelBuilderEx::connect() {
    auto channel = build();
    if (channel) {
        channel->connect();
    }
    return channel;
}

} // namespace ipc
} // namespace apollo
