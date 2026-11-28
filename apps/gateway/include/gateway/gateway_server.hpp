#pragma once

#include "gateway/config.hpp"
#include "gateway/gateway_control_server.hpp"
#include "gateway/ingress/client_ingress_server.hpp"
#include "gateway/ingress/client_packet_dispatcher.hpp"
#include "gateway/ingress/gateway_connection_registry.hpp"
#include "gateway/ingress/session_admission_service.hpp"
#include "gateway/m1_base_client.hpp"
#include "gateway/m1_egress.hpp"
#include "gateway/m1_route_client.hpp"
#include "gateway/session_manager.hpp"
#include "apollo/core/metrics/metric_registry.h"
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <chrono>
#include <thread>
#include <atomic>
#include <functional>
#include <mutex>
#include <unordered_map>

namespace apollo::net::tls {
class TlsServerContext;
}

namespace gateway {

// Message router
class MessageRouter {
public:
    using BaseResponseFn = std::function<void(SessionID,
                                              std::optional<std::vector<std::uint8_t>>)>;

    explicit MessageRouter(const GatewayConfig& config);
    ~MessageRouter();

    // Start the router
    void start();

    // Stop the router
    void stop();

    // One host-pump tick (advances M1 egress rx/tx and reply reclamation; the
    // mechanism spawns zero internal threads — called by the gateway pump
    // thread's acceptNewConnections loop)
    void pump();

    // Forward a message to WorldApp (M1 egress: legacy world frame → contract
    // wire forward)
    void forwardToWorld(SessionID sessionId, const RouteSnapshot& routeSnapshot,
                        const std::vector<uint8_t>& message);

    // Forward a message to BaseApp (dual nng Channel removed, P4-4 batch item
    // 2: the landing face = the m1Egress degraded contract; the real base face
    // is booked under P4-4 item 3, the zone M1 admission face)
    void forwardToBaseApp(SessionID sessionId, const std::vector<uint8_t>& message);

    // Client-frame downlink egress assembly (P2 real downlink; must be called
    // before start): when contract 939 client_deliver arrives, hand the full
    // client wire frame carried by World to the target session.
    // Gateway identity verification lives inside the M1 egress (config.gateway_id).
    void setDeliverToClient(std::function<void(SessionID, const std::vector<uint8_t>&)> fn);

    void setBaseForwarding(
        std::function<std::uint64_t(SessionID, const std::vector<std::uint8_t>&)> forward,
        BaseResponseFn onResponse);

    // Route-invalidation assembly (call before start): invoked when World
    // answers 2001 "simulation not hosted" (the host invalidates the session
    // route cache so the next intent re-resolves — see the M1Egress
    // RouteInvalidateFn note).
    void setRouteInvalidate(RouteInvalidateFn fn);

    RouteSnapshot buildDefaultRoute() const;

    // M1 egress observation face (null when degraded)
    M1Egress* egress() const { return m1Egress_.get(); }

    const BaseResponseFn& baseResponse() const { return baseResponse_; }

private:
    GatewayConfig config_;

    // cell face (2b-iii: the world nng channel pool retired; the M1 egress connects to a single endpoint directly)
    std::unique_ptr<M1Egress> m1Egress_;
    std::function<void(SessionID, const std::vector<uint8_t>&)> deliverToClient_;
    RouteInvalidateFn routeInvalidate_;    // 2001 route-invalidation egress (host side invalidates the cache)
    std::function<std::uint64_t(SessionID, const std::vector<std::uint8_t>&)> forwardToBase_;
    BaseResponseFn baseResponse_;

    std::atomic<bool> running_{false};
};

// Gateway server
class GatewayServer : private IClientIngressObserver {
public:
    explicit GatewayServer(const GatewayConfig& config);
    ~GatewayServer();

    // Start the server
    void start();

    // Stop the server
    void stop();

    // Whether the server is running
    bool isRunning() const { return running_; }

    // Actual listening port (port 0 = kernel-assigned; tests and the
    // orchestration face read it back here)
    std::uint16_t listenPort() const;

    // WS/WSS additional listeners' actual ports (0 = not assembled or not
    // started; L45 batch item 3 multi-listening)
    std::uint16_t wsListenPort() const;
    std::uint16_t wssListenPort() const;

    // Message router observation face (tests and the orchestration face read
    // the M1 egress counters here)
    MessageRouter* messageRouter() const { return messageRouter_.get(); }

    // Drain control host face (contract 954/955; the admission point sits on
    // the pump thread — the control-plane pump and the client ingress pump are
    // the same thread, so the state machine is single-threaded, exclusive, and
    // lock-free). op 1=begin (close the listener to stop new connections +
    // start the deadline, idempotent) / 2=status (snapshot); the return value
    // is rendered inline as 955.
    DrainStatus handleDrainRequest(const DrainControlRequest& request);

    // Drain state observation face (thread-safe; the terminal detail carries
    // the forced-close outcome — read via 955 status and logs).
    std::int32_t drainState() const {
        return drain_state_.load(std::memory_order_acquire);
    }

    // Actual port occupied by the drain control admission face (a kernel-assigned
    // port 0 is read back here; face closed/degraded = 0)
    std::uint16_t drainControlPort() const {
        return controlServer_ ? controlServer_->listenPort() : 0;
    }

    SessionID createPendingSession(const std::string& clientIP, uint16_t clientPort);
    SessionID createPendingSession(const ClientEndpoint& endpoint);
    ConnectionID sessionIdToConnectionId(SessionID sessionId) const;
    bool authenticateSession(SessionID sessionId, PlayerID playerId, const std::string& loginTicket);

    // Client admission face observation (wire GATEWAY_ASSIGN_REQUEST path;
    // cross-thread-safe atomics)
    std::uint64_t authRequests() const { return authRequests_.load(std::memory_order_acquire); }
    std::uint64_t authAccepted() const { return authAccepted_.load(std::memory_order_acquire); }
    std::uint64_t authRejected() const { return authRejected_.load(std::memory_order_acquire); }

    // Rejection observation (unauthenticated world/Base frame drops; sequence
    // gate duplicate-frame drops counted by SessionManager)
    std::uint64_t unauthenticatedWorldDrops() const {
        return unauthenticatedWorldDrops_.load(std::memory_order_acquire);
    }
    std::uint64_t unauthenticatedBaseDrops() const {
        return unauthenticatedBaseDrops_.load(std::memory_order_acquire);
    }
    std::uint64_t heartbeatTimeoutClosures() const {
        return heartbeatTimeoutClosures_.load(std::memory_order_acquire);
    }
    // Downlink binding-to-real-session gate (observation face): a 939 target
    // session is gone (destroyed on retention-window expiry / unknown id) or
    // the retained session has no connection (connectionId=0) — no socket gets
    // the frame; only a count is taken.
    std::uint64_t staleDownlinkDrops() const {
        return staleDownlinkDrops_.load(std::memory_order_acquire);
    }

    // Client ingress registered connection count (observation face; consumed
    // by dashboard /api/state)
    std::size_t getActiveConnectionCount() const {
        return ingressServer_ ? ingressServer_->activeConnections() : 0;
    }

    // Host-pump hook (for pump-driven side faces such as the dashboard; invoked
    // on the same pump tick — attached faces must obey pump-thread discipline
    // and never block). Must be set before start.
    void setPumpHook(std::function<void(std::uint64_t)> hook) { pumpHook_ = std::move(hook); }

    // /api/state snapshot rendering (called on the dashboard HTTP pump thread =
    // this process's host pump thread; the session face uses the manager lock
    // and the counter face is all atomics — no extra synchronization).
    std::string dashboardJson() const;

    // Base activation face peer-link readiness observation face (for
    // orchestration/tests; must not replace business waiting — after dialing,
    // activation is still governed by the call's return). Face closed/assembly
    // degraded = false.
    bool baseActivationReady() const {
        return baseClient_ && baseClient_->peerUp();
    }

    // Directory route-resolution face peer-link readiness observation face (for
    // orchestration/tests; directoryM1Port = 0 not assembled = false — the
    // route-resolution-absent state, where the first intent falls back to
    // buildDefaultRoute).
    bool routeResolutionReady() const {
        return m1RouteClient_ && m1RouteClient_->peerUp();
    }

    std::optional<ClientEndpoint> findClientEndpoint(SessionID sessionId) const;
    std::size_t getRegisteredConnectionCount() const;

    // Session count observation face (includes DISCONNECTED retained-state
    // sessions — the disconnect retention-window acceptance criterion:
    // after connections reach zero the session is still registered = retained).
    std::size_t getSessionCount() const;

    // Current owner-resolution seam for game Base forwarding (same semantics as
    // OrderDelivery::BaseResolver): re-resolved on every forward, returning
    // the address (host:port). nullopt = no current owner; rejections are not
    // cached. When unassembled, the activation face's initial route is kept
    // (pre-migration behavior unchanged).
    void setBaseResolver(
        std::function<std::optional<std::string>(PlayerID)> resolver);
    std::uint64_t baseForwardResolves() const;
    std::uint64_t baseForwardRejections() const;

private:
    void onConnectionOpened(ConnectionID connectionId, const ClientEndpoint& endpoint) override;
    void onPacketReceived(ConnectionID connectionId, std::span<const std::uint8_t> payload) override;
    void onConnectionClosed(ConnectionID connectionId, DisconnectReason reason) override;
    void onConnectionIdle(ConnectionID connectionId) override;

    // Client connection handling
    void acceptNewConnections();

    // Login-chain third link (L53: Base activates via the database): after
    // admission passes, two hops through the Base PlayerStore M1 admission
    // face — 1) PlayerActivate (database loads the Anchor) 2) PlayerBindSession
    // (session id + gateway identity written into SessionBinding).
    // false = any hop's transport absent or receipt failed (the caller rejects
    // authentication — face present = no authoritative confirmation, no
    // passage).
    bool activateAndBindAtBase(SessionID sessionId, PlayerID playerId);
    // Shared-ownership return: the calling face uses it outside the lock, so
    // shutdown clearing the table cannot dangle (audit M1 ownership face).
    std::shared_ptr<M1BaseClient> baseClientForEndpoint(const std::string& endpoint);

    // Handle client messages
    void handleClientMessage(SessionID sessionId, const std::vector<uint8_t>& message);

    // Client admission handling (wire GATEWAY_ASSIGN_REQUEST path; the login
    // chain's entry frame)
    void handleClientAuth(SessionID sessionId, const ClientPacketDispatchResult& dispatch,
                          const std::vector<uint8_t>& message);

    // Session continuity (L53 disconnect-reconnect): an uplink frame header
    // carrying a foreign session id = a reconnect-restore attempt. Only
    // accepted when this connection's fresh session is still unauthenticated
    // (an authenticated connection never changes session — line-jumping
    // prevention); on restore failure (id dead / window passed / non-retained
    // state) it silently falls back to the fresh session = the full re-login
    // path.
    void tryResumeSession(SessionID freshSessionId, SessionID retainedSessionId,
                          ConnectionID connectionId);

    // Heartbeat check thread
    void heartbeatCheckLoop();

    // metrics admin channel (pump-tick source-side render/consumer face): gauges
    // for the session/reply-correlation watermark (pendingAcks is read only on
    // the host pump thread — m1_egress thread discipline) and counters advanced
    // by absolute value (counter_advance_to)
    void recordMetrics();

    // Handle client disconnection (session continuity: check the retention
    // window first; if retained within the window, this path is skipped)
    void onClientDisconnect(SessionID sessionId, bool normalClose);

    // Session destruction close-out (delayed disconnect notice to the backend
    // + tear down the connection ledger + remove the session) — the common
    // terminal state of both the retention-window-expiry and no-retention paths.
    void destroySessionAndNotify(SessionID sessionId, bool normalClose);

    // Drain advancement (pump tick): when connections reach zero, land in
    // drained; when the deadline hits, force-close the lines (all closes reach
    // sockets via the handoff queue, in-flight client work is discarded — the
    // outcome is made visible in logs and status).
    void drain_pump(std::uint64_t now_ms);
    void enter_drained(const std::string& detail);

    // Send a message to the client
    void sendToClient(SessionID sessionId, const std::vector<uint8_t>& message);

    RouteSnapshot ensureRouteSnapshot(SessionID sessionId);
    std::optional<RouteSnapshot> fetchRouteSnapshot(SessionID sessionId);

    GatewayConfig config_;
    std::unique_ptr<SessionManager> sessionManager_;
#if !defined(_WIN32)
    // WSS credentials context (held by the multi-listener assembly; must be
    // destroyed before the ingress — the listener captures its SSL_CTX at
    // start). Windows: the TLS base does not enter the M1 batch, so no member here.
    std::unique_ptr<apollo::net::tls::TlsServerContext> tlsContext_;
#endif
    std::unique_ptr<ClientIngressServer> ingressServer_;
    std::unique_ptr<ClientPacketDispatcher> packetDispatcher_;
    std::unique_ptr<GatewayConnectionRegistry> connectionRegistry_;
    std::unique_ptr<SessionAdmissionService> admissionService_;
    std::unique_ptr<MessageRouter> messageRouter_;

    // M1 route-resolution client face (P4-4 batch item 4; directoryM1Port = 0
    // = not assembled, route resolution absent → buildDefaultRoute backstop)
    std::unique_ptr<M1RouteClient> m1RouteClient_;

    // Base M1 activation client face (L53 login-chain third link; baseM1Port =
    // 0 or assembly failure = not assembled, authentication degrades to the
    // tolerant face)
    std::unique_ptr<M1BaseClient> baseClient_;
    std::function<std::optional<std::string>(PlayerID)> baseResolver_;
    std::mutex baseResolverMutex_;
    std::mutex baseClientMutex_;
    std::map<std::string, std::shared_ptr<M1BaseClient>> routedBaseClients_;
    std::atomic<std::uint64_t> baseForwardResolves_{0};
    std::atomic<std::uint64_t> baseForwardRejections_{0};

    // Client admission face and rejection counters (dashboard /api/state data
    // source; multi-threaded atomics — the admission point sits on the host
    // pump thread, the heartbeat-timeout path on the heartbeat thread)
    std::atomic<std::uint64_t> authRequests_{0};
    std::atomic<std::uint64_t> authAccepted_{0};
    std::atomic<std::uint64_t> authRejected_{0};
    std::atomic<std::uint64_t> unauthenticatedWorldDrops_{0};
    std::atomic<std::uint64_t> unauthenticatedBaseDrops_{0};
    std::atomic<std::uint64_t> heartbeatTimeoutClosures_{0};
    std::atomic<std::uint64_t> staleDownlinkDrops_{0};
    std::atomic<std::uint64_t> pumpTicks_{0};

    // Process-lifetime origin (wall milliseconds; the /api/state uptime origin, fixed at class construction)
    std::uint64_t startedWallMs_{
        static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count())};

    // Host-pump hook (dashboard side pump face; invoked on the same pump tick)
    std::function<void(std::uint64_t)> pumpHook_;

    // Drain control admission face (P4 drain batch; controlM1Port = 0 or
    // assembly failure = not assembled, the ops-unreachable degraded face).
    // The on_request callback fires on this pump thread (see acceptNewConnections).
    std::unique_ptr<GatewayControlServer> controlServer_;

    // Drain state machine (P4 drain batch): the state atomic = cross-thread
    // observation face; the deadline and terminal summary are pump-thread
    // exclusive (admission point / advancement / receipt all on one thread).
    std::atomic<std::int32_t> drain_state_{kDrainServing};
    std::uint64_t drain_deadline_ms_{0};  // 0 = no deadline, drain naturally
    std::string drain_detail_;            // terminal summary (natural drain / deadline forced close)

    // The TCP listener belongs to the real ingress (link TcpListener); this class holds no raw fd

    std::atomic<bool> running_{false};
    std::thread acceptThread_;
    std::thread heartbeatThread_;
    std::vector<std::thread> workerThreads_;

    // metrics admin channel counter face (the references stay stable for the
    // registry's lifetime — see the registry header note; last* are shadow
    // readings of absolute values → Counter incremental advancement,
    // pump-thread exclusive)
    apollo::core::metrics::Counter& gatewayIntentsSentTotal_{
        apollo::core::metrics::MetricRegistry::instance().counter("gateway_intents_sent_total")};
    apollo::core::metrics::Counter& gatewayIntentsAckedTotal_{
        apollo::core::metrics::MetricRegistry::instance().counter("gateway_intents_acked_total")};
    apollo::core::metrics::Counter& gatewayIntentsFailedTotal_{
        apollo::core::metrics::MetricRegistry::instance().counter("gateway_intents_failed_total")};
    apollo::core::metrics::Counter& gatewayIntentsTimedOutTotal_{
        apollo::core::metrics::MetricRegistry::instance().counter("gateway_intents_timed_out_total")};
    apollo::core::metrics::Counter& gatewayIntentsUnforwardableTotal_{
        apollo::core::metrics::MetricRegistry::instance().counter("gateway_intents_unforwardable_total")};
    apollo::core::metrics::Counter& gatewayIntentsDroppedTotal_{
        apollo::core::metrics::MetricRegistry::instance().counter("gateway_intents_dropped_total")};
    std::uint64_t lastIntentsSent_{0};
    std::uint64_t lastIntentsAcked_{0};
    std::uint64_t lastIntentsFailed_{0};
    std::uint64_t lastIntentsTimedOut_{0};
    std::uint64_t lastIntentsUnforwardable_{0};
    std::uint64_t lastIntentsDropped_{0};
};

} // namespace gateway
