#pragma once

// Windows platform headers (must come first)
#ifdef _WIN32
    #ifndef _WINSOCKAPI_
        #define _WINSOCKAPI_    // prevent winsock.h inclusion
    #endif
    #include <winsock2.h>
    typedef SOCKET socket_t;
#else
    #include <sys/types.h>
    typedef int socket_t;
#endif

#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <atomic>
#include <thread>
#include <condition_variable>
#include <queue>
#include <chrono>

namespace apollo {
namespace net {

//==============================================================================
// Event types
//==============================================================================

enum class EventType : uint32_t {
    NONE = 0,
    READ = 1 << 0,      // readable
    WRITE = 1 << 1,     // writable
    ERR = 1 << 2,       // error
    EDGE_TRIGGER = 1 << 3  // edge-triggered (EPOLL only)
};

inline EventType operator|(EventType a, EventType b) {
    return static_cast<EventType>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

inline EventType operator&(EventType a, EventType b) {
    return static_cast<EventType>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}

inline EventType& operator|=(EventType& a, EventType b) {
    a = a | b;
    return a;
}

inline bool HasEvent(EventType events, EventType flag) {
    return (static_cast<uint32_t>(events) & static_cast<uint32_t>(flag)) != 0;
}

//==============================================================================
// Socket event callback
//==============================================================================

using SocketCallback = std::function<void(socket_t sockfd, EventType events)>;

//==============================================================================
// Timer ID
//==============================================================================

using TimerId = uint64_t;

//==============================================================================
// Timer callback
//==============================================================================

using TimerCallback = std::function<void()>;

//==============================================================================
// Event loop statistics
//==============================================================================

struct EventLoopStats {
    uint64_t loopCount = 0;        // loop iterations
    uint64_t eventsProcessed = 0;  // events handled
    uint64_t timersFired = 0;      // timers fired
    uint64_t wakeups = 0;          // wakeups
    uint64_t currentConnections = 0; // current connections
};

//==============================================================================
// Timer
//==============================================================================

class Timer {
public:
    Timer(TimerId id, TimerCallback cb, uint64_t intervalMs, bool periodic)
        : id_(id), callback_(std::move(cb)), intervalMs_(intervalMs), periodic_(periodic),
          lastTrigger_(std::chrono::steady_clock::now()) {
    }

    TimerId id() const { return id_; }
    uint64_t intervalMs() const { return intervalMs_; }
    bool periodic() const { return periodic_; }
    const TimerCallback& callback() const { return callback_; }

    // Compute the next fire time
    std::chrono::steady_clock::time_point nextTrigger() const {
        return lastTrigger_ + std::chrono::milliseconds(intervalMs_);
    }

    // Fire the timer
    void fire() {
        lastTrigger_ = std::chrono::steady_clock::now();
        if (callback_) {
            callback_();
        }
    }

    // Reset the timer
    void reset() {
        lastTrigger_ = std::chrono::steady_clock::now();
    }

private:
    TimerId id_;
    TimerCallback callback_;
    uint64_t intervalMs_;
    bool periodic_;
    std::chrono::steady_clock::time_point lastTrigger_;
};

//==============================================================================
// Event loop configuration
//==============================================================================

struct EventLoopConfig {
    uint32_t maxEvents = 1024;      // max events handled per pass
    int timeoutMs = 1000;           // poll/epoll_wait timeout
    bool enableTimer = true;        // enable timers
    bool enableStats = true;        // enable stats
};

//==============================================================================
// Event loop - enhanced Reactor
//==============================================================================

class EventLoop {
public:
    EventLoop();
    virtual ~EventLoop();

    // Non-copyable and non-movable
    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;
    EventLoop(EventLoop&&) = delete;
    EventLoop& operator=(EventLoop&&) = delete;

    // Initialize
    bool init(const EventLoopConfig& config = {});

    // Run the event loop
    bool run();

    // Run in a dedicated thread
    bool runInThread();

    // Stop the event loop
    void stop();

    // Wake up the event loop
    void wakeup();

    // Whether the loop is running
    bool isRunning() const;

    // Run a task on the event loop thread
    using Task = std::function<void()>;
    void executeInLoop(Task task);
    void executeInLoopAsync(Task task);

    //==========================================================================
    // Socket management
    //==========================================================================

    // Add a socket listener
    bool addSocket(socket_t sockfd, EventType events, SocketCallback callback);

    // Modify socket events
    bool modifySocket(socket_t sockfd, EventType events);

    // Remove a socket listener
    bool removeSocket(socket_t sockfd);

    //==========================================================================
    // Timer management
    //==========================================================================

    // Add a one-shot timer
    TimerId addTimer(uint64_t delayMs, TimerCallback callback);

    // Add a periodic timer
    TimerId addPeriodicTimer(uint64_t intervalMs, TimerCallback callback);

    // Remove a timer
    bool removeTimer(TimerId timerId);

    // Check whether a timer exists
    bool hasTimer(TimerId timerId) const;

    //==========================================================================
    // Statistics
    //==========================================================================

    EventLoopStats getStats() const;
    void resetStats();

private:
    // Process timers
    void processTimers();

    // Compute the next timer timeout
    int calculateNextTimeout();

    // Run pending tasks
    void processPendingTasks();

    // Implementation
    class Impl;
    Impl* impl_;
    std::thread eventThread_;
};

//==============================================================================
// Heartbeat manager
//==============================================================================

class HeartbeatManager {
public:
    using HeartbeatCallback = std::function<void(socket_t sockfd)>;
    using TimeoutCallback = std::function<void(socket_t sockfd)>;

    HeartbeatManager(EventLoop* loop);
    // Destructor: remove the periodic check timer — the callback captures
    // this; if the manager dies first the timer callback dereferences a
    // dangling this (audit P0#3)
    ~HeartbeatManager();

    // Add heartbeat monitoring
    void addHeartbeat(socket_t sockfd, uint64_t intervalMs,
                     HeartbeatCallback heartbeatCb,
                     TimeoutCallback timeoutCb);

    // Remove heartbeat monitoring
    void removeHeartbeat(socket_t sockfd);

    // Update the heartbeat (call on data received)
    void updateHeartbeat(socket_t sockfd);

    // Check for timeouts
    void checkTimeouts();

private:
    struct HeartbeatInfo {
        socket_t sockfd;
        uint64_t intervalMs;
        std::chrono::steady_clock::time_point lastBeat;
        HeartbeatCallback heartbeatCallback;
        TimeoutCallback timeoutCallback;
        TimerId timerId;
    };

    EventLoop* loop_;
    std::unordered_map<socket_t, HeartbeatInfo> heartbeats_;
    std::mutex mutex_;
    TimerId checkTimerId_;

    void onCheckTimer();
};

//==============================================================================
// Reconnect manager
//==============================================================================

class ReconnectManager {
public:
    using ReconnectCallback = std::function<bool()>;

    ReconnectManager(EventLoop* loop);
    // Destructor: remove every active reconnect timer (callbacks capture
    // this; if the manager dies first they dangle)
    ~ReconnectManager();

    // Add a reconnect task
    uint64_t addReconnect(const std::string& address, uint16_t port,
                         uint64_t intervalMs, uint32_t maxRetries,
                         ReconnectCallback callback);

    // Remove a reconnect task
    bool removeReconnect(uint64_t reconnectId);

    // Trigger a reconnect manually
    bool triggerReconnect(uint64_t reconnectId);

private:
    struct ReconnectInfo {
        uint64_t id;
        std::string address;
        uint16_t port;
        uint64_t intervalMs;
        uint32_t maxRetries;
        uint32_t currentRetries;
        ReconnectCallback callback;
        TimerId timerId;
        bool active;
    };

    EventLoop* loop_;
    std::unordered_map<uint64_t, ReconnectInfo> reconnects_;
    std::mutex mutex_;
    uint64_t nextReconnectId_;

    void onReconnectTimer(uint64_t reconnectId);
};

//==============================================================================
// Convenience global functions
//==============================================================================

// Get the current thread's event loop
EventLoop* getCurrentEventLoop();

// Set the current thread's event loop
void setCurrentEventLoop(EventLoop* loop);

} // namespace net
} // namespace apollo
