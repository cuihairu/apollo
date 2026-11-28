#pragma once

#include "socket.hpp"
#include <thread>
#include <unordered_map>
#include <atomic>
#include <functional>
#include <mutex>
#ifndef _WIN32
#include <vector>
#include <poll.h>
#endif

namespace apollo::net {

/// Event callback function
using EventCallback = std::function<void(socket_t sockfd, NetEventType events)>;

/// Reactor - cross-platform IO multiplexing wrapper
class Reactor {
public:
    Reactor();
    virtual ~Reactor();

    // No copy
    Reactor(const Reactor&) = delete;
    Reactor& operator=(const Reactor&) = delete;

    /// Initialize the reactor
    virtual bool Initialize();

    /// Shut down the reactor
    virtual void Shutdown();

    /// Add socket monitoring
    bool AddSocket(socket_t sockfd, NetEventType events, EventCallback callback);

    /// Modify socket monitoring events
    bool ModifySocket(socket_t sockfd, NetEventType events);

    /// Remove socket monitoring
    bool RemoveSocket(socket_t sockfd);

    /// Event loop (runs on a dedicated thread)
    virtual bool EventLoop();

    /// Stop the event loop
    virtual void Stop();

    /// Whether running
    bool IsRunning() const { return running_; }

private:
    struct SocketInfo {
        socket_t sockfd;
        NetEventType events;
        EventCallback callback;
    };

    std::unordered_map<socket_t, SocketInfo> socketMap_;
    std::mutex socketMutex_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopped_{false};
};

}  // namespace apollo::net
