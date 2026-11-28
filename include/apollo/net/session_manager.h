#pragma once

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <atomic>
#include <functional>
#include "apollo/utils/id_pool.h"
#include "apollo/utils/loop_buffer.h"
#include "apollo/utils/data_queue.h"

namespace apollo {
namespace net {

class ISession;
class IConnection;

/// Session state
enum class SessionState {
    Disconnected = 0,
    Connecting = 1,
    Connected = 2,
    Authenticated = 3,
    Closing = 4
};

/// Session event
enum class SessionEvent {
    Connected = 1,
    Disconnected = 2,
    DataReceived = 3,
    DataSent = 4,
    Error = 5,
    Timeout = 6
};

/// Session information
struct SessionInfo {
    uint64_t sessionId;
    uint64_t playerId;
    std::string remoteAddress;
    uint16_t remotePort;
    SessionState state;
    uint64_t connectTime;      // connection time (millisecond timestamp)
    uint64_t lastActiveTime;   // last active time
    uint64_t totalRecvBytes;
    uint64_t totalSentBytes;
    uint32_t recvPackets;
    uint32_t sentPackets;

    SessionInfo()
        : sessionId(0), playerId(0), remotePort(0)
        , state(SessionState::Disconnected)
        , connectTime(0), lastActiveTime(0)
        , totalRecvBytes(0), totalSentBytes(0)
        , recvPackets(0), sentPackets(0) {}
};

/// Session listener
class ISessionListener {
public:
    virtual ~ISessionListener() = default;

    /// Connection established
    virtual void onConnected(uint64_t sessionId) = 0;

    /// Connection closed
    virtual void onDisconnected(uint64_t sessionId, int reason) = 0;

    /// Data received
    virtual void onDataReceived(uint64_t sessionId, const void* data, size_t length) = 0;

    /// Data sent
    virtual void onDataSent(uint64_t sessionId) = 0;

    /// Authentication succeeded
    virtual void onAuthenticated(uint64_t sessionId, uint64_t playerId) = 0;

    /// Session timed out
    virtual void onTimeout(uint64_t sessionId) = 0;
};

/// Session interface
class ISession {
public:
    virtual ~ISession() = default;

    /// Get the session ID
    virtual uint64_t getSessionId() const = 0;

    /// Get the player ID
    virtual uint64_t getPlayerId() const = 0;

    /// Set the player ID
    virtual void setPlayerId(uint64_t playerId) = 0;

    /// Get the session state
    virtual SessionState getState() const = 0;

    /// Send data
    virtual bool send(const void* data, size_t length) = 0;

    /// Send data (vector overload)
    virtual bool send(const std::vector<uint8_t>& data) = 0;

    /// Close the session
    virtual void close(int reason = 0) = 0;

    /// Update the session (timeout checks, etc.)
    virtual void update(uint64_t currentTime) = 0;

    /// Get session info (by-value snapshot; state tracks the live atomic state)
    virtual SessionInfo getInfo() const = 0;
};

/// Network connection interface
class IConnection {
public:
    virtual ~IConnection() = default;

    virtual int getFd() const = 0;
    virtual bool isConnected() const = 0;
    virtual bool send(const void* data, size_t length) = 0;
    virtual int receive(void* buffer, size_t size) = 0;
    virtual void close() = 0;
    virtual std::string getRemoteAddress() const = 0;
    virtual uint16_t getRemotePort() const = 0;
};

/// Session implementation
class Session : public ISession {
public:
    Session(uint64_t sessionId, std::unique_ptr<IConnection> connection,
            ISessionListener* listener);
    ~Session() override;

    // ISession implementation
    uint64_t getSessionId() const override { return info_.sessionId; }
    uint64_t getPlayerId() const override { return info_.playerId; }
    void setPlayerId(uint64_t playerId) override {
        info_.playerId = playerId;
        // CAS: atomically transition to Authenticated only from Connected. If
        // a concurrent close sets Disconnected first, CAS fails: no revival
        // of a closed session and no onAuthenticated callback.
        SessionState expected = SessionState::Connected;
        if (state_.compare_exchange_strong(
                expected, SessionState::Authenticated,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            if (listener_) {
                listener_->onAuthenticated(info_.sessionId, playerId);
            }
        }
    }
    SessionState getState() const override {
        return state_.load(std::memory_order_acquire);
    }

    bool send(const void* data, size_t length) override;
    bool send(const std::vector<uint8_t>& data) override;
    void close(int reason = 0) override;
    void update(uint64_t currentTime) override;
    SessionInfo getInfo() const override {
        SessionInfo info = info_;
        info.state = state_.load(std::memory_order_acquire);
        return info;
    }

    /// Set the timeout (milliseconds)
    void setTimeout(uint32_t timeoutMs) { timeoutMs_ = timeoutMs; }

    /// Get the timeout (milliseconds)
    uint32_t getTimeoutMs() const { return timeoutMs_; }

    /// Mark as connected
    void markConnected();

    /// Handle received data
    void handleReceivedData(const void* data, size_t length);

    /// Get the connection object
    IConnection* getConnection() { return connection_.get(); }

private:
    SessionInfo info_;
    // Concurrency surface (out-of-lock broadcast send vs concurrent
    // closeSession close read/write): info_.state is non-atomic, so a
    // concurrent send read / close write is a data-race UB (CR finding).
    // Legacy modules have no live references; here an atomic state_ closes
    // off the concurrent path; info_.state is only initialized at
    // construction (getInfo() overwrites it with state_, so the snapshot
    // matches the real state).
    std::atomic<SessionState> state_{SessionState::Disconnected};
    std::unique_ptr<IConnection> connection_;
    ISessionListener* listener_;
    uint32_t timeoutMs_;

    // Send buffer
    static constexpr size_t SEND_BUFFER_SIZE = 64 * 1024;
    std::vector<uint8_t> sendBuffer_;
    size_t sendBufferOffset_;

    // Receive buffer
    static constexpr size_t RECV_BUFFER_SIZE = 64 * 1024;
    uint8_t recvBuffer_[RECV_BUFFER_SIZE];
};

/// Session manager
class SessionManager : public ISessionListener {
public:
    /// Get the singleton
    static SessionManager& instance();

    /// Initialize
    bool initialize(uint32_t maxSessions = 10000);

    /// Shut down
    void shutdown();

    /// Create a session
    ISession* createSession(std::unique_ptr<IConnection> connection);

    /// Get a session
    ISession* getSession(uint64_t sessionId);

    /// Get a session by player ID
    ISession* getSessionByPlayerId(uint64_t playerId);

    /// Close a session
    void closeSession(uint64_t sessionId, int reason = 0);

    /// Close a session by player ID
    void closeSessionByPlayerId(uint64_t playerId, int reason = 0);

    /// Update all sessions
    void update(uint64_t currentTime);

    /// Get the current session count
    size_t getSessionCount() const { return sessionCount_; }

    /// Get the maximum session count
    size_t getMaxSessions() const { return maxSessions_; }

    /// Set the listener
    void setListener(ISessionListener* listener) { listener_ = listener; }

    /// Set the default timeout
    void setDefaultTimeout(uint32_t timeoutMs) { defaultTimeoutMs_ = timeoutMs; }

    // ISessionListener implementation
    void onConnected(uint64_t sessionId) override;
    void onDisconnected(uint64_t sessionId, int reason) override;
    void onDataReceived(uint64_t sessionId, const void* data, size_t length) override;
    void onDataSent(uint64_t sessionId) override;
    void onAuthenticated(uint64_t sessionId, uint64_t playerId) override;
    void onTimeout(uint64_t sessionId) override;

    /// Get all session IDs
    std::vector<uint64_t> getAllSessionIds() const;

    /// Kick a player
    bool kickPlayer(uint64_t playerId, int reason = 0);

    /// Broadcast a message to all sessions
    size_t broadcast(const void* data, size_t length, uint64_t exceptSessionId = 0);

private:
    SessionManager();
    ~SessionManager();

    // Detach the session and finish the map bookkeeping (no callbacks);
    // return it for the caller to close after dropping the lock (close fires
    // onDisconnected and the listener can re-enter the manager — calling it
    // under the lock would self-deadlock, audit P1#10)
    std::shared_ptr<Session> internalCloseSession(uint64_t sessionId, int reason);

    utils::IdPool sessionIdPool_;
    // Broadcasting sends one by one after dropping the lock; if sessions_
    // held raw unique_ptr, a concurrent closeSession erasing the map would
    // destroy the Session (use-after-free). Holding shared_ptr keeps targets
    // alive across the out-of-lock broadcast (after close, send sees
    // !isConnected and returns safely).
    std::unordered_map<uint64_t, std::shared_ptr<Session>> sessions_;
    std::unordered_map<uint64_t, uint64_t> playerIdToSessionId_;  // playerId -> sessionId
    size_t sessionCount_;
    size_t maxSessions_;
    uint32_t defaultTimeoutMs_;
    ISessionListener* listener_;
    mutable std::mutex mutex_;
};

/// Session helpers
namespace SessionHelper {

/// Send a packet (with a length header)
bool sendPacket(ISession* session, const void* data, size_t length);

/// Receive and process a complete packet
void processPacket(ISession* session, const uint8_t* buffer, size_t length,
                   std::function<void(const void*, size_t)> handler);

} // namespace SessionHelper

} // namespace net
} // namespace apollo
