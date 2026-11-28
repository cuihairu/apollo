/**
 * @file session_manager.cpp
 * @brief Session manager implementation
 */

#include "apollo/net/session_manager.h"
#include "apollo/utils/time.h"
#include <algorithm>
#include <cstring>

namespace apollo {
namespace net {

//==============================================================================
// Session implementation
//==============================================================================

Session::Session(uint64_t sessionId, std::unique_ptr<IConnection> connection,
                 ISessionListener* listener)
    : connection_(std::move(connection))
    , listener_(listener)
    , timeoutMs_(300000)  // default timeout: 5 minutes
    , sendBufferOffset_(0) {
    info_.sessionId = sessionId;
    info_.state = SessionState::Connecting;
    state_.store(SessionState::Connecting, std::memory_order_release);
    info_.connectTime = static_cast<uint64_t>(utils::Time::now());
    info_.lastActiveTime = info_.connectTime;

    if (connection_) {
        info_.remoteAddress = connection_->getRemoteAddress();
        info_.remotePort = connection_->getRemotePort();
    }

    sendBuffer_.reserve(SEND_BUFFER_SIZE);
}

Session::~Session() {
    if (connection_) {
        connection_->close();
    }
}

void Session::markConnected() {
    state_.store(SessionState::Connected, std::memory_order_release);
    if (listener_) {
        listener_->onConnected(info_.sessionId);
    }
}

bool Session::send(const void* data, size_t length) {
    if (!connection_ || !connection_->isConnected()) {
        return false;
    }

    const auto st = state_.load(std::memory_order_acquire);
    if (st == SessionState::Closing ||
        st == SessionState::Disconnected) {
        return false;
    }

    // If there is pending unsent data, it should be buffered first
    if (sendBufferOffset_ > 0) {
        // Simplified handling: just attempt the send directly
        // The real implementation should buffer and keep sending
    }

    const bool sent = connection_->send(data, length);
    if (sent) {
        info_.totalSentBytes += length;
        info_.sentPackets++;
        info_.lastActiveTime = static_cast<uint64_t>(utils::Time::now());

        if (listener_) {
            listener_->onDataSent(info_.sessionId);
        }
        return true;
    }

    return false;
}

bool Session::send(const std::vector<uint8_t>& data) {
    return send(data.data(), data.size());
}

void Session::close(int reason) {
    if (state_.load(std::memory_order_acquire) == SessionState::Disconnected) {
        return;
    }

    state_.store(SessionState::Disconnected, std::memory_order_release);

    if (connection_) {
        connection_->close();
    }

    if (listener_) {
        listener_->onDisconnected(info_.sessionId, reason);
    }
}

void Session::update(uint64_t currentTime) {
    // Check for timeout
    uint64_t elapsed = currentTime - info_.lastActiveTime;
    if (elapsed > timeoutMs_) {
        if (listener_) {
            listener_->onTimeout(info_.sessionId);
        }
        close(1);  // disconnect on timeout
    }
}

void Session::handleReceivedData(const void* data, size_t length) {
    info_.totalRecvBytes += length;
    info_.recvPackets++;
    info_.lastActiveTime = static_cast<uint64_t>(utils::Time::now());

    if (listener_) {
        listener_->onDataReceived(info_.sessionId, data, length);
    }
}

//==============================================================================
// SessionManager implementation
//==============================================================================

SessionManager::SessionManager()
    : sessionCount_(0)
    , maxSessions_(10000)
    , defaultTimeoutMs_(300000)
    , listener_(nullptr) {
}

SessionManager::~SessionManager() {
    shutdown();
}

SessionManager& SessionManager::instance() {
    static SessionManager instance;
    return instance;
}

bool SessionManager::initialize(uint32_t maxSessions) {
    std::lock_guard<std::mutex> lock(mutex_);

    maxSessions_ = maxSessions;
    sessionIdPool_ = utils::IdPool(1, maxSessions);
    return true;
}

void SessionManager::shutdown() {
    std::vector<std::shared_ptr<Session>> toClose;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        toClose.reserve(sessions_.size());
        for (auto& pair : sessions_) {
            toClose.push_back(std::move(pair.second));
        }
        sessions_.clear();
        playerIdToSessionId_.clear();
        sessionCount_ = 0;
    }

    // close outside the lock: the onDisconnected callback may reenter the
    // manager (audit P1#10)
    for (auto& session : toClose) {
        session->close(0);
    }
}

ISession* SessionManager::createSession(std::unique_ptr<IConnection> connection) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (sessionCount_ >= maxSessions_) {
        return nullptr;  // session table full
    }

    uint64_t sessionId = sessionIdPool_.allocate();
    if (sessionId == UINT32_MAX) {
        return nullptr;  // IDs exhausted
    }

    auto session = std::make_shared<Session>(sessionId, std::move(connection), listener_);
    session->setTimeout(defaultTimeoutMs_);
    session->markConnected();

    ISession* ptr = session.get();
    sessions_[sessionId] = std::move(session);
    sessionCount_++;

    return ptr;
}

ISession* SessionManager::getSession(uint64_t sessionId) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = sessions_.find(sessionId);
    return (it != sessions_.end()) ? it->second.get() : nullptr;
}

ISession* SessionManager::getSessionByPlayerId(uint64_t playerId) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = playerIdToSessionId_.find(playerId);
    if (it == playerIdToSessionId_.end()) {
        return nullptr;
    }
    auto sessionIt = sessions_.find(it->second);
    if (sessionIt == sessions_.end()) {
        return nullptr;
    }

    return sessionIt->second.get();
}

void SessionManager::closeSession(uint64_t sessionId, int reason) {
    std::shared_ptr<Session> session;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        session = internalCloseSession(sessionId, reason);
    }
    // close outside the lock: the onDisconnected callback may reenter the
    // manager (audit P1#10)
    if (session) {
        session->close(reason);
    }
}

void SessionManager::closeSessionByPlayerId(uint64_t playerId, int reason) {
    uint64_t sessionId = 0;
    std::shared_ptr<Session> session;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        auto it = playerIdToSessionId_.find(playerId);
        if (it == playerIdToSessionId_.end()) {
            return;
        }
        sessionId = it->second;
        session = internalCloseSession(sessionId, reason);
    }
    // close outside the lock (audit P1#10)
    if (session) {
        session->close(reason);
    }
}

// Only does the mapping bookkeeping and extracts the session; no listener
// callback is triggered while holding the lock: close() calls
// listener_->onDisconnected, and typical listener implementations reenter
// the manager (look up sessions / kick players / broadcast), so calling
// close with mutex_ held self-deadlocks (std::mutex is non-recursive,
// audit P1#10). The caller closes after releasing the lock.
std::shared_ptr<Session> SessionManager::internalCloseSession(uint64_t sessionId, int reason) {
    auto it = sessions_.find(sessionId);
    if (it == sessions_.end()) {
        return nullptr;
    }

    // remove the player mapping
    std::shared_ptr<Session> session = std::move(it->second);
    uint64_t playerId = session->getPlayerId();
    if (playerId != 0) {
        playerIdToSessionId_.erase(playerId);
    }

    sessions_.erase(it);
    sessionIdPool_.release(sessionId);
    sessionCount_--;

    return session;
}

void SessionManager::update(uint64_t currentTime) {
    // The read-only snapshot for the timeout decision happens under the
    // lock; onTimeout and the session close (which triggers onDisconnected)
    // are both triggered outside it — listeners may reenter the manager, and
    // the original implementation called session->update under the lock,
    // which self-deadlocked (audit P1#10)
    std::vector<std::shared_ptr<Session>> timedOut;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        timedOut.reserve(sessions_.size());
        for (auto& pair : sessions_) {
            const SessionInfo info = pair.second->getInfo();
            if (info.state != SessionState::Disconnected &&
                currentTime - info.lastActiveTime > pair.second->getTimeoutMs()) {
                timedOut.push_back(pair.second);
            }
        }
    }

    for (auto& session : timedOut) {
        if (listener_) {
            listener_->onTimeout(session->getSessionId());
        }
        // Session::close returns early idempotently for an already
        // disconnected session, so onDisconnected is not fired twice
        session->close(1);
    }

    // Reap disconnected sessions (internalCloseSession only does bookkeeping
    // and triggers no callback, so it may run under the lock; close has
    // already been done outside the lock on other paths, so it is not
    // repeated here)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<uint64_t> deadIds;
        deadIds.reserve(sessions_.size());
        for (auto& pair : sessions_) {
            if (pair.second->getState() == SessionState::Disconnected) {
                deadIds.push_back(pair.first);
            }
        }
        for (uint64_t id : deadIds) {
            internalCloseSession(id, 0);
        }
    }
}

void SessionManager::onConnected(uint64_t sessionId) {
    if (listener_) {
        listener_->onConnected(sessionId);
    }
}

void SessionManager::onDisconnected(uint64_t sessionId, int reason) {
    // notify the upper layer
    if (listener_) {
        listener_->onDisconnected(sessionId, reason);
    }

    // remove the mapping
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = sessions_.find(sessionId);
        if (it != sessions_.end()) {
            uint64_t playerId = it->second->getPlayerId();
            if (playerId != 0) {
                playerIdToSessionId_.erase(playerId);
            }
        }
    }
}

void SessionManager::onDataReceived(uint64_t sessionId, const void* data, size_t length) {
    if (listener_) {
        listener_->onDataReceived(sessionId, data, length);
    }
}

void SessionManager::onDataSent(uint64_t sessionId) {
    if (listener_) {
        listener_->onDataSent(sessionId);
    }
}

void SessionManager::onAuthenticated(uint64_t sessionId, uint64_t playerId) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        playerIdToSessionId_[playerId] = sessionId;
    }

    if (listener_) {
        listener_->onAuthenticated(sessionId, playerId);
    }
}

void SessionManager::onTimeout(uint64_t sessionId) {
    if (listener_) {
        listener_->onTimeout(sessionId);
    }
}

std::vector<uint64_t> SessionManager::getAllSessionIds() const {
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<uint64_t> result;
    result.reserve(sessions_.size());

    for (const auto& pair : sessions_) {
        result.push_back(pair.first);
    }

    return result;
}

bool SessionManager::kickPlayer(uint64_t playerId, int reason) {
    std::shared_ptr<Session> session;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        auto it = playerIdToSessionId_.find(playerId);
        if (it == playerIdToSessionId_.end()) {
            return false;
        }

        session = internalCloseSession(it->second, reason);
    }
    // close outside the lock (audit P1#10)
    if (session) {
        session->close(reason);
    }
    return true;
}

size_t SessionManager::broadcast(const void* data, size_t length, uint64_t exceptSessionId) {
    std::vector<std::shared_ptr<Session>> sessions;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sessions.reserve(sessions_.size());
        for (auto& pair : sessions_) {
            if (pair.first != exceptSessionId) {
                sessions.push_back(pair.second);
            }
        }
    }

    size_t sentCount = 0;
    for (const auto& session : sessions) {
        if (session->send(data, length)) {
            ++sentCount;
        }
    }

    return sentCount;
}

//==============================================================================
// SessionHelper implementation
//==============================================================================

namespace SessionHelper {

bool sendPacket(ISession* session, const void* data, size_t length) {
    if (!session) {
        return false;
    }

    // Header and body combined into a single send (audit P1#10): the
    // original sent the length header and the body in two separate sends;
    // if the second failed, the length header was already on the wire with
    // no body behind it — the peer parser would swallow the bytes of the
    // following packets as body, and the whole stream was skewed from then
    // on (a send failure must disconnect; the stream cannot be resumed).
    uint32_t packetLength = static_cast<uint32_t>(length);
    std::vector<uint8_t> packet(4 + length);
    packet[0] = static_cast<uint8_t>((packetLength >> 24) & 0xFF);
    packet[1] = static_cast<uint8_t>((packetLength >> 16) & 0xFF);
    packet[2] = static_cast<uint8_t>((packetLength >> 8) & 0xFF);
    packet[3] = static_cast<uint8_t>(packetLength & 0xFF);
    if (data && length > 0) {
        std::memcpy(packet.data() + 4, data, length);
    }

    if (!session->send(packet.data(), packet.size())) {
        // Send failed: disconnect to stop parsing on a skewed stream
        // (audit P1#10 fix)
        session->close(2);
        return false;
    }

    return true;
}

void processPacket(ISession* session, const uint8_t* buffer, size_t length,
                   std::function<void(const void*, size_t)> handler) {
    if (!session || !buffer || length < 4) {
        return;
    }

    static thread_local utils::ByteLoopBuffer packetBuffer(64 * 1024);

    // write the received data
    packetBuffer.write(buffer, length);

    // process complete packets
    while (packetBuffer.availableRead() >= 4) {
        // read the packet length
        uint8_t lengthHeader[4];
        (void)packetBuffer.peek(lengthHeader, 4);

        uint32_t packetLength = (static_cast<uint32_t>(lengthHeader[0]) << 24) |
                                (static_cast<uint32_t>(lengthHeader[1]) << 16) |
                                (static_cast<uint32_t>(lengthHeader[2]) << 8) |
                                static_cast<uint32_t>(lengthHeader[3]);

        if (packetLength > 64 * 1024) {
            // packet too large: error path
            packetBuffer.clear();
            return;
        }

        if (packetBuffer.availableRead() < 4 + packetLength) {
            // incomplete data: wait for more
            break;
        }

        // skip the length header
        packetBuffer.skip(4);

        // read the packet payload
        std::vector<uint8_t> packetData(packetLength);
        packetBuffer.read(packetData.data(), packetLength);

        // invoke the handler
        if (handler) {
            handler(packetData.data(), packetLength);
        }
    }
}

} // namespace SessionHelper

} // namespace net
} // namespace apollo
