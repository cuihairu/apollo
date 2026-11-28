#include "gateway/session_manager.hpp"
#include "gateway/self_name.hpp"
#include <chrono>

namespace gateway {

SessionManager::SessionManager(std::uint32_t gateway_id) {
    // The session id base carries the gateway identity domain (multi-gateway
    // coexistence on one plane: two gateways both starting from 1 would collide
    // in the World session table; single gateway gateway_id 0 base 1 = legacy
    // numbering compatibility).
    nextSessionId_.store(gateway_id_base(gateway_id));
}

SessionID SessionManager::createSession(
    const std::string& clientIP,
    uint16_t clientPort,
    ConnectionID connectionId
) {
    std::lock_guard<std::mutex> lock(mutex_);

    SessionID sessionId = nextSessionId_++;

    auto session = std::make_shared<ClientConnection>();
    session->connectionId = connectionId;
    session->sessionId = sessionId;
    session->playerId = 0;
    session->clientIP = clientIP;
    session->clientPort = clientPort;
    session->state = SessionState::CONNECTING;
    session->lastHeartbeatMs = getCurrentTimeMs();

    sessions_[sessionId] = session;

    return sessionId;
}

std::shared_ptr<ClientConnection> SessionManager::getSession(SessionID sessionId) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = sessions_.find(sessionId);
    if (it != sessions_.end()) {
        return it->second;
    }
    return nullptr;
}

void SessionManager::removeSession(SessionID sessionId) {
    std::lock_guard<std::mutex> lock(mutex_);
    sessions_.erase(sessionId);
}

void SessionManager::bindPlayer(SessionID sessionId, PlayerID playerId) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = sessions_.find(sessionId);
    if (it != sessions_.end()) {
        it->second->playerId = playerId;
        it->second->state = SessionState::AUTHENTICATED;
    }
}

void SessionManager::bindConnection(SessionID sessionId, ConnectionID connectionId) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = sessions_.find(sessionId);
    if (it != sessions_.end()) {
        it->second->connectionId = connectionId;
    }
}

void SessionManager::setState(SessionID sessionId, SessionState state) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = sessions_.find(sessionId);
    if (it != sessions_.end()) {
        it->second->state = state;
    }
}

void SessionManager::updateHeartbeat(SessionID sessionId) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = sessions_.find(sessionId);
    if (it != sessions_.end()) {
        it->second->lastHeartbeatMs = getCurrentTimeMs();
    }
}

bool SessionManager::acceptUplinkSequence(SessionID sessionId, uint64_t sequence) {
    // Duplicate/out-of-order rule (L51): track a watermark per session.
    // 0 = no-sequence placeholder header (passes through without advancing the
    // watermark -- placeholder frames do not take part in dedup); <= watermark =
    // replay/duplicate, rejected; > watermark = accepted and advanced
    // (gap = a dropped-frame hole in stream transport, tolerated without
    // stalling the chain).
    if (sequence == 0) {
        return true;
    }
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = sessions_.find(sessionId);
    if (it == sessions_.end()) {
        return true;  // unknown session: the dispatch layer rejects it anyway (do not overstep by swallowing frames here)
    }
    auto& session = *it->second;
    if (sequence <= session.uplinkSeqWatermark) {
        ++duplicateUplinkFrames_;
        return false;  // replay/duplicate: rejected
    }
    session.uplinkSeqWatermark = sequence;
    return true;
}

uint64_t SessionManager::nextBindGeneration(SessionID sessionId) {
    // Session binding generation issue (L116 session_version source; +1 on each
    // rebind of a retained session; 0 for an unknown session -- the binding
    // plane only issues numbers for registered sessions).
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(sessionId);
    if (it == sessions_.end()) {
        return 0;
    }
    return ++it->second->bindGeneration;
}

uint64_t SessionManager::duplicateUplinkFrames() const {
    return duplicateUplinkFrames_.load();
}

void SessionManager::assignRoute(SessionID sessionId, const RouteSnapshot& routeSnapshot) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = sessions_.find(sessionId);
    if (it != sessions_.end()) {
        it->second->routeSnapshot = routeSnapshot;
        if (routeSnapshot.isAssigned()) {
            it->second->state = SessionState::IN_GAME;
        }
    }
}

void SessionManager::clearRoute(SessionID sessionId) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = sessions_.find(sessionId);
    if (it != sessions_.end()) {
        it->second->routeSnapshot = {};
        if (it->second->playerId != 0) {
            it->second->state = SessionState::AUTHENTICATED;
        }
    }
}

std::shared_ptr<ClientConnection> SessionManager::bindPlayerAndRoute(
    SessionID sessionId,
    PlayerID playerId,
    const RouteSnapshot& routeSnapshot
) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = sessions_.find(sessionId);
    if (it == sessions_.end()) {
        return nullptr;
    }

    it->second->playerId = playerId;
    it->second->routeSnapshot = routeSnapshot;
    it->second->state = routeSnapshot.isAssigned()
        ? SessionState::IN_GAME
        : SessionState::AUTHENTICATED;
    return it->second;
}

std::vector<std::shared_ptr<ClientConnection>> SessionManager::getAllSessions() {
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<std::shared_ptr<ClientConnection>> result;
    result.reserve(sessions_.size());

    for (auto& pair : sessions_) {
        result.push_back(pair.second);
    }

    return result;
}

size_t SessionManager::getSessionCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sessions_.size();
}

std::vector<SessionID> SessionManager::checkTimeouts(int timeoutMs) {
    std::vector<SessionID> timeoutSessions;

    std::lock_guard<std::mutex> lock(mutex_);

    int64_t now = getCurrentTimeMs();

    for (auto& pair : sessions_) {
        if (pair.second->state == SessionState::DISCONNECTED) {
            continue;  // retained state is exempt from the heartbeat timeout (checkRetentions rules it separately)
        }
        int64_t elapsed = now - pair.second->lastHeartbeatMs;
        if (elapsed > timeoutMs) {
            timeoutSessions.push_back(pair.first);
        }
    }

    return timeoutSessions;
}

bool SessionManager::markDisconnected(SessionID sessionId) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = sessions_.find(sessionId);
    if (it == sessions_.end() || it->second->playerId == 0 ||
        it->second->state == SessionState::DISCONNECTED) {
        return false;  // missing / unauthenticated / already retained: nothing to retain
    }
    it->second->state = SessionState::DISCONNECTED;
    it->second->disconnectedAtMs = getCurrentTimeMs();
    it->second->connectionId = 0;  // no live transport to deliver to (sendToClient drops at its landing point)
    return true;
}

bool SessionManager::resumeSession(SessionID sessionId, ConnectionID connectionId,
                                   std::int64_t retentionMs) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = sessions_.find(sessionId);
    if (it == sessions_.end() || it->second->state != SessionState::DISCONNECTED) {
        return false;  // missing / not retained (already resumed or already destroyed)
    }
    if (retentionMs <= 0 || getCurrentTimeMs() - it->second->disconnectedAtMs > retentionMs) {
        return false;  // window expired (also guards the expiry-destruction race)
    }
    it->second->connectionId = connectionId;
    it->second->state = it->second->routeSnapshot.isAssigned() ? SessionState::IN_GAME
                                                               : SessionState::AUTHENTICATED;
    it->second->disconnectedAtMs = 0;
    it->second->lastHeartbeatMs = getCurrentTimeMs();
    return true;
}

std::vector<SessionID> SessionManager::checkRetentions(std::int64_t retentionMs) {
    std::vector<SessionID> expired;

    std::lock_guard<std::mutex> lock(mutex_);

    if (retentionMs <= 0) {
        return expired;
    }
    const int64_t now = getCurrentTimeMs();
    for (auto& pair : sessions_) {
        if (pair.second->state == SessionState::DISCONNECTED &&
            now - pair.second->disconnectedAtMs > retentionMs) {
            expired.push_back(pair.first);
        }
    }

    return expired;
}

bool SessionManager::hasSession(SessionID sessionId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sessions_.find(sessionId) != sessions_.end();
}

int64_t SessionManager::getCurrentTimeMs() const {
    auto now = std::chrono::steady_clock::now();
    auto duration = now.time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
}

} // namespace gateway
