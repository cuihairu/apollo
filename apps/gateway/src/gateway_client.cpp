#include "gateway/gateway_server.hpp"
#include "gateway_server_detail.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"
#include <chrono>
#include <exception>
#include <span>
#include <string>
#include <vector>

//==============================================================================
// Client frame admission plane (gateway_server split unit: frame dispatch /
// admission handling / Base activation binding / downlink egress and route
// snapshot resolution)
//==============================================================================

namespace gateway {

namespace {

// Library-side log outlet (single definition in server_detail, forwarded here
// -- defined in gateway_server.cpp)
apollo::core::log::Logger& glog() {
    return server_detail::glog();
}

std::string routeLabel(const RouteSnapshot& routeSnapshot) {
    std::ostringstream stream;
    stream << "world=" << routeSnapshot.worldId
           << ", instance=" << routeSnapshot.instanceId
           << ", space=" << routeSnapshot.spaceId
           << ", version=" << routeSnapshot.routeVersion
           << ", topo=" << routeSnapshot.topologyVersion
           << ", cell=" << routeSnapshot.cellId
           << ", sim_epoch=" << routeSnapshot.simulationEpoch
           << ", session_ver=" << routeSnapshot.sessionVersion
           << ", write_gen=" << routeSnapshot.writeGen
           << ", url=" << routeSnapshot.worldServerUrl;
    return stream.str();
}
constexpr std::uint32_t kM1RouteTimeoutMs = 500;  // upper bound for synchronous route resolution wait
} // namespace

void GatewayServer::handleClientMessage(SessionID sessionId, const std::vector<uint8_t>& message) {
    if (!packetDispatcher_) {
        return;
    }

    const auto dispatch = packetDispatcher_->dispatch(
        std::span<const std::uint8_t>(message.data(), message.size()));

    if (dispatch.kind == ClientPacketKind::Invalid) {
        glog().warning("Gateway dropped malformed client message for session "
                       + std::to_string(sessionId));
        return;
    }

    // audit P1#11: partial client frames / bad JSON throw raw from decodeBody
    // (previously outside the try block) and, on escaping the host pump thread,
    // crash the process -- the dispatch entry point now provides a blanket
    // backstop: drop the session
    try {
    switch (dispatch.kind) {
        case ClientPacketKind::Heartbeat: {
            sessionManager_->updateHeartbeat(sessionId);

            const auto body = std::vector<uint8_t>(
                message.begin() + sizeof(apollo::protocol::MessageHeader),
                message.end());
            const auto ping = apollo::protocol::MessageCodec::decodeBody<apollo::protocol::Ping>(body);
            apollo::protocol::Pong pong;
            pong.timestamp = ping.timestamp;
            sendToClient(sessionId, apollo::protocol::MessageCodec::encode(pong, sessionId));
            return;
        }

        case ClientPacketKind::Login:
            // Client admission (login flow entry frame): exchange ticket for a
            // session binding. GATEWAY_ASSIGN is the only client-admission word
            // on the gateway side of the login flow -- LOGIN_REQUEST belongs to
            // the login app and never goes through the gateway.
            handleClientAuth(sessionId, dispatch, message);
            return;

        case ClientPacketKind::Chat:
            // ChatApp removal (P3-4 prescription 3): the fleet has no chat
            // process; chat packets are explicitly dropped instead of hanging
            // off a ghost backend connection (chat downstream to be rebuilt
            // with the chat gameplay batch)
            if (sessionManager_->hasSession(sessionId)) {
                glog().warning("Gateway dropped chat message for session "
                               + std::to_string(sessionId)
                               + " (chat backend not wired)");
            }
            return;

        case ClientPacketKind::World: {
            auto session = sessionManager_->getSession(sessionId);
            if (!session || session->playerId == 0) {
                ++unauthenticatedWorldDrops_;
                glog().warning(
                    "Gateway rejected unauthenticated world message for session "
                    + std::to_string(sessionId));
                return;
            }
            const auto routeSnapshot = ensureRouteSnapshot(sessionId);
            if (!routeSnapshot.isAssigned()) {
                glog().error("Gateway cannot route world message for session "
                             + std::to_string(sessionId));
                return;
            }
            messageRouter_->forwardToWorld(sessionId, routeSnapshot, message);
            return;
        }

        case ClientPacketKind::Base:
            if (auto session = sessionManager_->getSession(sessionId);
                !session || session->playerId == 0) {
                ++unauthenticatedBaseDrops_;
                glog().warning(
                    "Gateway rejected unauthenticated base message for session "
                    + std::to_string(sessionId));
                return;
            }
            messageRouter_->forwardToBaseApp(sessionId, message);
            return;

        case ClientPacketKind::Invalid:
            return;
    }
    } catch (const std::exception&) {
        glog().warning("Gateway dropped malformed client message for session "
                       + std::to_string(sessionId));
        sessionManager_->removeSession(sessionId);
    }
}

// Client admission handling (login flow entry frame; called from the host pump
// thread). GATEWAY_ASSIGN_REQUEST{playerId, sessionId, loginTicket} -> admission
// plane ruling (login M1 admission or tolerance plane) -> Base activation chain
// (when the plane is present) -> bindPlayer. The GATEWAY_ASSIGN_RESPONSE reply is
// addressed by this session id; the admission contract is identical to
// authenticateSession's -- this frame merely moves the in-process call site to
// a wire-visible plane.
void GatewayServer::handleClientAuth(SessionID sessionId,
                                     const ClientPacketDispatchResult& dispatch,
                                     const std::vector<uint8_t>& message) {
    ++authRequests_;

    const auto session = sessionManager_->getSession(sessionId);
    if (!session) {
        ++authRejected_;
        return;  // session already destroyed: nowhere to address, silently dropped
    }
    if (dispatch.messageType != apollo::protocol::MessageType::GATEWAY_ASSIGN_REQUEST) {
        ++authRejected_;
        // LOGIN_REQUEST and other login-family frames belong to the login app;
        // the gateway does not accept them (reply success=false with a reason so
        // the client cannot mistake this for admission).
        apollo::protocol::GatewayAssignResponse decline;
        decline.success = false;
        decline.gatewayHost = config_.host;
        decline.gatewayPort = listenPort();
        decline.errorMessage = "gateway accepts GATEWAY_ASSIGN_REQUEST only (login handled by login app)";
        sendToClient(sessionId, apollo::protocol::MessageCodec::encode(decline, sessionId));
        return;
    }
    if (session->playerId != 0) {
        ++authRejected_;
        glog().warning("Gateway auth rejected for session " + std::to_string(sessionId) +
                       " (already bound to player " + std::to_string(session->playerId) + ")");
        apollo::protocol::GatewayAssignResponse decline;
        decline.success = false;
        decline.gatewayHost = config_.host;
        decline.gatewayPort = listenPort();
        decline.errorMessage = "session already authenticated";
        sendToClient(sessionId, apollo::protocol::MessageCodec::encode(decline, sessionId));
        return;
    }

    apollo::protocol::GatewayAssignRequest request;
    try {
        const auto body = std::vector<uint8_t>(
            message.begin() + sizeof(apollo::protocol::MessageHeader), message.end());
        request = apollo::protocol::MessageCodec::decodeBody<apollo::protocol::GatewayAssignRequest>(body);
    } catch (const std::exception&) {
        ++authRejected_;
        glog().warning("Gateway auth dropped malformed assign frame for session "
                       + std::to_string(sessionId));
        apollo::protocol::GatewayAssignResponse decline;
        decline.success = false;
        decline.gatewayHost = config_.host;
        decline.gatewayPort = listenPort();
        decline.errorMessage = "malformed assign request";
        sendToClient(sessionId, apollo::protocol::MessageCodec::encode(decline, sessionId));
        return;
    }

    // Admission ruling (login M1 admission plane or tolerance plane) + Base
    // activation chain (when the plane is present) + bindPlayer -- contract kept
    // single-sourced with authenticateSession.
    const bool accepted = authenticateSession(sessionId, request.playerId, request.loginTicket);

    apollo::protocol::GatewayAssignResponse response;
    response.success = accepted;
    response.gatewayHost = config_.host;
    response.gatewayPort = listenPort();
    response.token = request.loginTicket;
    if (!accepted) {
        ++authRejected_;
        response.errorMessage = "admission rejected";
        glog().warning("Gateway auth rejected for session " + std::to_string(sessionId) +
                       " player " + std::to_string(request.playerId));
    } else {
        ++authAccepted_;
        glog().info("Gateway authenticated session " + std::to_string(sessionId) +
                    " for player " + std::to_string(request.playerId));
    }
    sendToClient(sessionId, apollo::protocol::MessageCodec::encode(response, sessionId));
}

SessionID GatewayServer::createPendingSession(const std::string& clientIP, uint16_t clientPort) {
    return createPendingSession(ClientEndpoint{clientIP, clientPort});
}

SessionID GatewayServer::createPendingSession(const ClientEndpoint& endpoint) {
    const auto connectionId = connectionRegistry_->registerConnection(endpoint);
    const auto sessionId = sessionManager_->createSession(endpoint.address, endpoint.port, connectionId);
    connectionRegistry_->attachSession(connectionId, sessionId);
    return sessionId;
}

ConnectionID GatewayServer::sessionIdToConnectionId(SessionID sessionId) const {
    const auto connection = connectionRegistry_->getConnectionBySession(sessionId);
    return connection ? connection->connectionId : 0;
}

bool GatewayServer::authenticateSession(
    SessionID sessionId,
    PlayerID playerId,
    const std::string& loginTicket
) {
    auto session = sessionManager_->getSession(sessionId);
    if (!session) {
        return false;
    }

    if (!admissionService_) {
        return false;
    }

    const auto admission = admissionService_->admit({sessionId, playerId, loginTicket});
    if (!admission.accepted) {
        return false;
    }

    // Third link of the login chain (L53): Base activation via database -- when
    // the plane is present (baseM1Port != 0 and wired up) = activate/bind failure
    // rejects the login (no authoritative confirmation, no admission); when the
    // plane is absent = fall back to tolerance (admission passes, player bound;
    // legacy semantics).
    if (baseClient_ && !activateAndBindAtBase(sessionId, playerId)) {
        return false;
    }

    sessionManager_->bindPlayer(sessionId, playerId);
    return true;
}

bool GatewayServer::activateAndBindAtBase(SessionID sessionId, PlayerID playerId) {
    namespace protocol = apollo::protocol;
    const std::chrono::milliseconds kTimeoutMs(500);  // synchronous wait cap (same as admission plane)

    // 1. Activation: database loads the Anchor (PlayerStore activatePlayer).
    protocol::PlayerActivateRequest activate;
    activate.playerId = playerId;
    auto reply = baseClient_->call(protocol::MessageCodec::encode(activate, sessionId),
                                   kTimeoutMs);
    if (!reply) {
        glog().warning("Base activation unreachable for player "
                       + std::to_string(playerId));
        return false;
    }
    try {
        if (reply->size() < sizeof(protocol::MessageHeader)) {
            return false;
        }
        const auto header = protocol::MessageCodec::parseHeader(*reply);
        if (static_cast<protocol::MessageType>(header.type) !=
            protocol::MessageType::PLAYER_ACTIVATE_RESPONSE) {
            return false;
        }
        protocol::PlayerActivateResponse parsed;
        const std::vector<std::uint8_t> body(reply->begin() + sizeof(protocol::MessageHeader),
                                             reply->end());
        protocol::MessageCodec::decodeBody(body, parsed);
        if (!parsed.success) {
            glog().warning("Base activation rejected for player "
                           + std::to_string(playerId) + ": " + parsed.errorMessage);
            return false;
        }
    } catch (const std::exception&) {
        return false;  // malformed reply = no authoritative confirmation
    }

    // 2. Binding: write the session id + gateway identity into SessionBinding
    //    (the downlink channel's landing point).
    // session_version = binding generation for this session (L116: kept for
    // reconnect/rebind with +1, first bind of a new session is 1; 0 for unknown
    // sessions = the legacy undeclared-contract case).
    protocol::PlayerBindSessionRequest bind;
    bind.playerId = playerId;
    bind.sessionId = sessionId;
    bind.gatewayId = config_.gatewayId;
    bind.gatewayAddr = config_.host + ":" + std::to_string(listenPort());
    bind.sessionVersion = sessionManager_->nextBindGeneration(sessionId);
    reply = baseClient_->call(protocol::MessageCodec::encode(bind, sessionId), kTimeoutMs);
    if (!reply) {
        glog().warning("Base session bind unreachable for session "
                       + std::to_string(sessionId));
        return false;
    }
    try {
        if (reply->size() < sizeof(protocol::MessageHeader)) {
            return false;
        }
        const auto header = protocol::MessageCodec::parseHeader(*reply);
        if (static_cast<protocol::MessageType>(header.type) !=
            protocol::MessageType::PLAYER_BIND_SESSION_RESPONSE) {
            return false;
        }
        protocol::PlayerBindSessionResponse parsed;
        const std::vector<std::uint8_t> body(reply->begin() + sizeof(protocol::MessageHeader),
                                             reply->end());
        protocol::MessageCodec::decodeBody(body, parsed);
        if (!parsed.success) {
            glog().warning("Base session bind rejected for session "
                           + std::to_string(sessionId) + ": " + parsed.errorMessage);
            return false;
        }
    } catch (const std::exception&) {
        return false;
    }

    glog().info("Player " + std::to_string(playerId) + " activated at Base, session "
                + std::to_string(sessionId) + " bound");
    return true;
}

void GatewayServer::sendToClient(SessionID sessionId, const std::vector<uint8_t>& message) {
    auto session = sessionManager_->getSession(sessionId);
    if (!session || session->connectionId == 0 || !ingressServer_) {
        // Downlink binding gate: target session missing or has no retained
        // connection -- do not deliver to any socket (late / foreign-session 939
        // must not cross wires), count for observability (staleDownlinkDrops).
        staleDownlinkDrops_.fetch_add(1, std::memory_order_relaxed);
        glog().info("Gateway sendToClient placeholder for session "
                    + std::to_string(sessionId));
        return;
    }

    ingressServer_->send(session->connectionId, std::span<const std::uint8_t>(message.data(), message.size()));
}

RouteSnapshot GatewayServer::ensureRouteSnapshot(SessionID sessionId) {
    auto session = sessionManager_->getSession(sessionId);
    if (!session) {
        return {};
    }

    if (session->routeSnapshot.isAssigned()) {
        return session->routeSnapshot;
    }

    if (const auto resolved = fetchRouteSnapshot(sessionId); resolved.has_value()) {
        sessionManager_->assignRoute(sessionId, *resolved);
        glog().info("Gateway resolved route snapshot for session "
                    + std::to_string(sessionId) + ": " + routeLabel(*resolved));
        return *resolved;
    }

    const auto routeSnapshot = messageRouter_->buildDefaultRoute();
    sessionManager_->assignRoute(sessionId, routeSnapshot);

    glog().info("Gateway assigned route snapshot for session "
                + std::to_string(sessionId) + ": " + routeLabel(routeSnapshot));

    return routeSnapshot;
}

std::optional<RouteSnapshot> GatewayServer::fetchRouteSnapshot(SessionID sessionId) {
    auto session = sessionManager_->getSession(sessionId);
    if (!session) {
        return std::nullopt;
    }

    // Route resolution = manager control-plane M1 RPC (P4-4 batch 4 wiring;
    // batch 5 stub path retired). Missing transport / malformed envelope =
    // route resolution absent (nullopt -> buildDefaultRoute backstop, same seam
    // as the stub era).
    if (m1RouteClient_) {
        try {
            apollo::protocol::PlayerResolveRouteRequest request;
            request.playerId = session->playerId;
            request.sessionId = sessionId;
            const auto response = m1RouteClient_->call(
                apollo::protocol::MessageCodec::encode(request, sessionId),
                std::chrono::milliseconds(kM1RouteTimeoutMs));
            if (response) {
                const auto header = apollo::protocol::MessageCodec::parseHeader(*response);
                if (static_cast<apollo::protocol::MessageType>(header.type) ==
                    apollo::protocol::MessageType::PLAYER_RESOLVE_ROUTE_RESPONSE) {
                    apollo::protocol::PlayerResolveRouteResponse parsed;
                    const std::vector<uint8_t> body(
                        response->begin() + sizeof(apollo::protocol::MessageHeader),
                        response->end());
                    apollo::protocol::MessageCodec::decodeBody(body, parsed);
                    if (parsed.success) {
                        RouteSnapshot routeSnapshot;
                        routeSnapshot.worldId = parsed.worldId;
                        routeSnapshot.mapId = parsed.mapId;
                        routeSnapshot.instanceId = parsed.instanceId;
                        routeSnapshot.spaceId = parsed.spaceId;
                        routeSnapshot.routeVersion = parsed.routeVersion;
                        routeSnapshot.topologyVersion = parsed.topologyVersion;  // L117 separate-domain mapping
                        routeSnapshot.cellId = parsed.cellId;  // L116 subtype-domain mapping
                        routeSnapshot.simulationEpoch = parsed.simulationEpoch;
                        routeSnapshot.sessionVersion = parsed.sessionVersion;
                        routeSnapshot.writeGen = parsed.writeGen;  // L118 ownership-domain mapping
                        // L122 gateway direct-endpoint discovery plane: owning cell M1
                        // endpoint mapping -- egress goes directly to the owning cell via
                        // 932 (no physical relay through the World manager).
                        routeSnapshot.cellHost = parsed.cellHost;
                        routeSnapshot.cellPort = static_cast<std::uint16_t>(parsed.cellPort);
                        // L122 base business direct-endpoint discovery plane: owning Base M1
                        // endpoint mapping -- forwarding goes directly to the owning Base at
                        // the 918 landing point (no static link through the activation plane).
                        routeSnapshot.baseHost = parsed.baseHost;
                        routeSnapshot.basePort = static_cast<std::uint16_t>(parsed.basePort);
                        routeSnapshot.worldServerUrl = config_.worldUrl;
                        return routeSnapshot;
                    }
                    return std::nullopt;  // success=false = route not ready
                }
                // frame type mismatch = malformed envelope -> backstop
            }
        } catch (const std::exception&) {
            // malformed response body -> backstop
        }
    }
    return std::nullopt;
}

} // namespace gateway
