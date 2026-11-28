#include "gateway/gateway_server.hpp"
#include "gateway_server_detail.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"
#include <chrono>
#include <span>
#include <thread>
#include <vector>

//==============================================================================
// Session and connection surface (gateway_server split unit: ingress observer
// callbacks / session retention window / disconnect-destruction close out /
// heartbeat timeout thread)
//==============================================================================

namespace gateway {

namespace {

// Library-side log outlet (single definition in server_detail, forwarded by
// this unit — definition lives in gateway_server.cpp)
apollo::core::log::Logger& glog() {
    return server_detail::glog();
}

std::vector<uint8_t> encodeDisconnectMessage(SessionID sessionId, PlayerID playerId, bool normalClose) {
    apollo::protocol::GatewayClientDisconnect message;
    message.sessionId = sessionId;
    message.playerId = playerId;
    message.normalClose = normalClose;
    return apollo::protocol::MessageCodec::encode(message);
}
} // namespace

void GatewayServer::onConnectionOpened(ConnectionID connectionId, const ClientEndpoint& endpoint) {
    // Register under the connection id assigned by ingress (attach-only
    // without register was a hidden pit in stub-era dead code — the first
    // packet would land with a registry lookup miss).
    connectionRegistry_->registerConnection(connectionId, endpoint);
    const auto sessionId = sessionManager_->createSession(endpoint.address, endpoint.port, connectionId);
    connectionRegistry_->attachSession(connectionId, sessionId);
}

void GatewayServer::onPacketReceived(ConnectionID connectionId, std::span<const std::uint8_t> payload) {
    connectionRegistry_->touch(connectionId);

    const auto connection = connectionRegistry_->getConnection(connectionId);
    if (!connection || connection->sessionId == 0) {
        return;
    }

    auto sessionId = connection->sessionId;
    bool haveHeader = false;
    apollo::protocol::MessageHeader header{};
    if (payload.size() >= sizeof(apollo::protocol::MessageHeader)) {
        // Session continuity (L53): an uplink frame header carrying a
        // different session id = a reconnect-resume attempt (the client
        // remembers its old session id and sends it on the new connection's
        // first packet). A malformed envelope / mismatched magic = treat as
        // no resume attempt (the dispatcher separately lands it as Invalid);
        // the ingress does not throw on a malformed header.
        try {
            header = apollo::protocol::MessageCodec::parseHeader(payload.data(), payload.size());
            haveHeader = true;
            if (header.sessionId != 0 && header.sessionId != sessionId) {
                tryResumeSession(sessionId, header.sessionId, connectionId);
                const auto rebound = connectionRegistry_->getConnection(connectionId);
                if (rebound) {
                    sessionId = rebound->sessionId;
                }
            }
        } catch (const std::exception&) {
            // Malformed envelope: skip the resume logic and the sequence gate (the dispatcher separately lands it as Invalid)
        }
    }

    // Uplink duplicate/out-of-order rule (L51): after resume resolution,
    // pass the sequence gate by the final session — a replay/duplicate frame
    // (≤ high-water mark) is no longer dispatched to business (counted in
    // SessionManager); out-of-order gaps are tolerated under stream-transport
    // semantics. Rebinding on resume happens before the gate, so an
    // old-sequence replay of the old session id is judged against that
    // original session's high-water mark.
    if (haveHeader && !sessionManager_->acceptUplinkSequence(sessionId, header.sequence)) {
        glog().warning("Uplink sequence gate dropped session " + std::to_string(sessionId)
                       + " sequence=" + std::to_string(header.sequence));
        return;
    }

    handleClientMessage(
        sessionId,
        std::vector<std::uint8_t>(payload.begin(), payload.end())
    );
}

void GatewayServer::tryResumeSession(SessionID freshSessionId, SessionID retainedSessionId,
                                     ConnectionID connectionId) {
    const auto fresh = sessionManager_->getSession(freshSessionId);
    if (!fresh || fresh->playerId != 0 || freshSessionId == retainedSessionId) {
        return;  // this connection is already authenticated (guards a takeover) or it is a same-id echo: not a resume
    }

    if (!sessionManager_->resumeSession(retainedSessionId, connectionId,
                                        config_.sessionRetentionMs)) {
        glog().info("Gateway session resume rejected for session "
                    + std::to_string(retainedSessionId) +
                    " (not retained, window expired, or already resumed)");
        return;  // falling back to the fresh session = the full re-login path
    }

    sessionManager_->removeSession(freshSessionId);
    connectionRegistry_->attachSession(connectionId, retainedSessionId);

    const auto resumed = sessionManager_->getSession(retainedSessionId);
    glog().info("Gateway resumed session " + std::to_string(retainedSessionId) +
                " for player " + std::to_string(resumed ? resumed->playerId : 0) +
                " on new connection " + std::to_string(connectionId));
}

void GatewayServer::onConnectionClosed(ConnectionID connectionId, DisconnectReason reason) {
    const auto connection = connectionRegistry_->getConnection(connectionId);
    if (!connection) {
        return;
    }

    if (connection->sessionId != 0) {
        onClientDisconnect(connection->sessionId, reason == DisconnectReason::NormalClose);
        return;
    }

    connectionRegistry_->markClosed(connectionId);
    connectionRegistry_->removeConnection(connectionId);
}

void GatewayServer::onConnectionIdle(ConnectionID connectionId) {
    connectionRegistry_->markIdle(connectionId);
}

void GatewayServer::heartbeatCheckLoop() {
    while (running_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(config_.heartbeatCheckIntervalMs));

        // Check for timed-out sessions
        auto timeoutSessions = sessionManager_->checkTimeouts(config_.sessionTimeoutMs);

        for (auto sessionId : timeoutSessions) {
            ++heartbeatTimeoutClosures_;
            glog().info("Session " + std::to_string(sessionId)
                        + " timeout, disconnecting...");
            onClientDisconnect(sessionId, false);
        }

        // Session continuity (L53): destroy when the retention window expires — the deferred disconnect notification reaches the backend only now.
        for (auto sessionId : sessionManager_->checkRetentions(config_.sessionRetentionMs)) {
            glog().info("Session " + std::to_string(sessionId)
                        + " reconnect window expired, disconnecting...");
            destroySessionAndNotify(sessionId, false);
        }
    }
}

void GatewayServer::onClientDisconnect(SessionID sessionId, bool normalClose) {
    auto session = sessionManager_->getSession(sessionId);
    if (!session) return;

    // Session continuity (L53 reconnect): a disconnected authenticated
    // session enters the retention window — the connection is torn down but
    // the session is kept (playerId / route snapshot / session id unchanged),
    // and the backend disconnect notification is deferred until the window
    // expires (resume within the window means no notification; the Zone-side
    // 907/908 resume handshake comes with the world link batch, this batch is
    // gateway-local). An unauthenticated session has nothing to retain (a
    // reconnect is a brand-new session); retention=0 closes the window and
    // restores the old semantics (destroy on disconnect).
    if (config_.sessionRetentionMs > 0) {
        const auto connectionId = session->connectionId;  // read first: mark sets it to 0
        if (sessionManager_->markDisconnected(sessionId)) {
            glog().info("Session " + std::to_string(sessionId)
                        + " disconnected, retained for reconnect window");
            if (connectionId != 0) {
                if (ingressServer_) {
                    ingressServer_->close(connectionId,
                                          normalClose ? DisconnectReason::NormalClose
                                                      : DisconnectReason::IdleTimeout);
                }
                connectionRegistry_->markClosed(connectionId);
                connectionRegistry_->removeConnection(connectionId);
            }
            return;
        }
    }

    destroySessionAndNotify(sessionId, normalClose);
}

void GatewayServer::destroySessionAndNotify(SessionID sessionId, bool normalClose) {
    auto session = sessionManager_->getSession(sessionId);
    if (!session) return;

    const auto endpoint = connectionRegistry_->findEndpointBySession(sessionId);
    const auto clientAddress = endpoint.has_value() ? endpoint->address : session->clientIP;
    const auto clientPort = endpoint.has_value() ? endpoint->port : session->clientPort;

    glog().info("Client " + clientAddress + ":" + std::to_string(clientPort)
                + " disconnected (" + (normalClose ? "normal" : "timeout") + ")");

    // Notify the backend service
    auto data = encodeDisconnectMessage(sessionId, session->playerId, normalClose);

    if (session->state == SessionState::IN_GAME) {
        messageRouter_->forwardToWorld(sessionId, session->routeSnapshot, data);
        messageRouter_->forwardToBaseApp(sessionId, data);
    }

    if (session->connectionId != 0) {
        // With the session gone the TCP connection must be truly closed
        // (especially on the heartbeat-timeout path — leaving it open would
        // create a zombie connection where every packet lands); on an
        // already-closed connection this is a late op, dropped on arrival by
        // the ingress.
        if (ingressServer_) {
            ingressServer_->close(session->connectionId,
                                  normalClose ? DisconnectReason::NormalClose
                                              : DisconnectReason::IdleTimeout);
        }
        connectionRegistry_->markClosed(session->connectionId);
        connectionRegistry_->removeConnection(session->connectionId);
    }

    // Remove the session
    sessionManager_->removeSession(sessionId);
}

} // namespace gateway
