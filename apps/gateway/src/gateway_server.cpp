#include "gateway/gateway_server.hpp"
#include "gateway/self_name.hpp"
#include "gateway/ingress/ingress_fan_in.hpp"
#include "gateway/ingress/tcp_client_ingress_server.hpp"
#include "gateway/ingress/ws_client_ingress_server.hpp"
#include "apollo/core/log/log_manager.h"
#include "apollo/net/tls/tls_transport.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <limits>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <utility>
#if !defined(_WIN32)
#include <unistd.h>
#endif
#include "gateway_server_detail.hpp"

namespace gateway {

namespace server_detail {

// Single definition of the library-side log outlet (shared by gateway_server
// split units — declared in the detail header, cat=gateway_server lookup key
// unchanged)
apollo::core::log::Logger& glog() {
    return *apollo::core::log::global_log_manager().createLogger("gateway_server");
}

} // namespace server_detail

namespace {

// Library-side log outlet (single definition in server_detail, forwarded by
// this unit — definition lives in gateway_server.cpp)
apollo::core::log::Logger& glog() {
    return server_detail::glog();
}

constexpr std::uint32_t kM1BaseForwardTimeoutMs = 500;

std::optional<std::pair<std::string, std::uint16_t>> parseEndpoint(
    const std::string& endpoint) {
    std::string host;
    std::string portText;

    if (!endpoint.empty() && endpoint.front() == '[') {
        const auto close = endpoint.find(']');
        if (close == std::string::npos || close + 2 != endpoint.size() ||
            endpoint[close + 1] != ':') {
            return std::nullopt;
        }
        host = endpoint.substr(1, close - 1);
        portText = endpoint.substr(close + 2);
    } else {
        const auto colon = endpoint.rfind(':');
        if (colon == std::string::npos || colon == 0 || colon + 1 == endpoint.size()) {
            return std::nullopt;
        }
        host = endpoint.substr(0, colon);
        portText = endpoint.substr(colon + 1);
    }

    if (host.empty() || portText.empty() || portText.size() > 5) {
        return std::nullopt;
    }
    for (const char digit : portText) {
        if (digit < '0' || digit > '9') {
            return std::nullopt;
        }
    }

    const auto port = std::strtoul(portText.c_str(), nullptr, 10);
    if (port == 0 || port > std::numeric_limits<std::uint16_t>::max()) {
        return std::nullopt;
    }
    return std::pair<std::string, std::uint16_t>{host, static_cast<std::uint16_t>(port)};
}
} // namespace

#if !defined(_WIN32)
namespace {

// Multi-listener client ingress assembly (L45 batch 3): a TCP plaintext
// primary ingress plus optional WS/WSS child ingresses, partitioned into
// mutually exclusive id ranges (TCP 0 / WS 1<<40 / WSS 2<<40). Both
// wsPort/wssPort 0 = the original single-TCP-ingress form (no fan-in).
// Missing WSS credentials or a failed load is an assembly rejection
// (credentials are an explicit deployment integration, net-abstraction §5.9
// — never silently degrade to plaintext); a listen bind failure belongs to
// the start surface (same terms as TCP: fail loudly).
struct AssembledIngress {
    std::unique_ptr<apollo::net::tls::TlsServerContext> tlsContext;
    std::unique_ptr<ClientIngressServer> server;
};

AssembledIngress assemble_client_ingress(const GatewayConfig& config) {
    const std::size_t max_conns = static_cast<std::size_t>(config.maxConnections);
    std::vector<IngressFanInBinding> bindings;
    bindings.push_back(IngressFanInBinding{
        makeTcpClientIngressServer(config.host, config.port, max_conns, 0), 0});

    std::unique_ptr<apollo::net::tls::TlsServerContext> tls_context;
    if (config.wsPort != 0) {
        WsIngressConfig ws;
        ws.host = config.host;
        ws.port = config.wsPort;
        ws.path = config.wsPath;
        ws.maxConnections = max_conns;
        ws.connectionIdBase = 1 * kIngressFanInIdStride;
        bindings.push_back(IngressFanInBinding{
            makeWsClientIngressServer(ws), ws.connectionIdBase});
    }
    if (config.wssPort != 0) {
        if (config.tlsCertPath.empty() || config.tlsKeyPath.empty()) {
            throw std::runtime_error(
                "wss ingress enabled but tls cert/key not configured (--tls-cert/--tls-key)");
        }
        tls_context = std::make_unique<apollo::net::tls::TlsServerContext>();
        const auto loaded = tls_context->load(config.tlsCertPath, config.tlsKeyPath);
        if (!loaded.ok) {
            throw std::runtime_error("wss tls context load failed: " + loaded.error);
        }
        WsIngressConfig wss;
        wss.host = config.host;
        wss.port = config.wssPort;
        wss.path = config.wsPath;
        wss.tls = tls_context.get();
        wss.maxConnections = max_conns;
        wss.connectionIdBase = 2 * kIngressFanInIdStride;
        bindings.push_back(IngressFanInBinding{
            makeWsClientIngressServer(wss), wss.connectionIdBase});
    }

    if (bindings.size() == 1) {
        return {nullptr, std::move(bindings[0].server)};
    }
    return {std::move(tls_context), makeIngressFanIn(std::move(bindings))};
}

} // namespace
#endif // !_WIN32

namespace {

// Admission transport is optional (P4-4 batch 1): nonzero loginM1Port = the
// link M1 surface (dialing the login admission service); missing assembly
// degrades (prescription 1) to the degraded-tolerance service, without
// blocking process startup.
std::unique_ptr<SessionAdmissionService> makeAdmissionService(const GatewayConfig& config) {
    if (config.loginM1Port == 0) {
        return makeDefaultSessionAdmissionService();
    }
    auto linkService = makeLinkSessionAdmissionService(
        config.loginM1Host, config.loginM1Port, config.worldM1RouteJson,
        gateway_self_name(config.gatewayId));
    if (!linkService) {
        glog().warning("gateway login M1 admission degraded: route table unavailable ("
                       + config.worldM1RouteJson + "), admission degrades tolerant");
        return makeDefaultSessionAdmissionService();
    }
    return linkService;
}

} // namespace

//==============================================================================
// GatewayServer lifecycle and assembly (constructor / start-stop / Base
// forwarding / listen-port observation)
//==============================================================================

GatewayServer::GatewayServer(const GatewayConfig& config)
    : config_(config)
    , sessionManager_(std::make_unique<SessionManager>(config.gatewayId))
    , packetDispatcher_(std::make_unique<ClientPacketDispatcher>())
    , connectionRegistry_(std::make_unique<GatewayConnectionRegistry>())
    , admissionService_(makeAdmissionService(config))
    , messageRouter_(std::make_unique<MessageRouter>(config)) {
    // Multi-listener assembly happens in the constructor (a credential load
    // failure throws here): tlsContext_ is declared before ingressServer_ and
    // is therefore destroyed after it (the listener holds its SSL_CTX).
#if !defined(_WIN32)
    auto assembled = assemble_client_ingress(config_);
    tlsContext_ = std::move(assembled.tlsContext);
    ingressServer_ = std::move(assembled.server);
#else
    ingressServer_ = makeTcpClientIngressServer(
        config_.host, config_.port, static_cast<std::size_t>(config_.maxConnections));
#endif
}

GatewayServer::~GatewayServer() {
    stop();
}

void GatewayServer::start() {
    if (running_) return;

    // Client-frame egress (P2 real downstream; assembled before start):
    // World 939 return → M1 egress decodes fields → sendToClient (a real
    // send when the session is live).
    messageRouter_->setDeliverToClient(
        [this](SessionID sessionId, const std::vector<uint8_t>& message) {
            sendToClient(sessionId, message);
        });
    // Route-invalidation outlet (cache invalidation batch · L122 slice):
    // World 2001 "simulation not hosted" → void the session route cache
    // (clearRoute) so the next intent re-resolves via ensureRouteSnapshot —
    // a late stale cell/space hint cannot keep hitting on leftover cache.
    // Callback runs on the pump thread (SessionManager is thread-safe).
    messageRouter_->setRouteInvalidate(
        [this](SessionID sessionId) {
            if (sessionManager_) {
                sessionManager_->clearRoute(sessionId);
            }
        });
    messageRouter_->setBaseForwarding(
        [this](SessionID sessionId, const std::vector<uint8_t>& message) {
            std::function<std::optional<std::string>(PlayerID)> resolver;
            {
                std::lock_guard<std::mutex> guard(baseResolverMutex_);
                resolver = baseResolver_;
            }
            if (resolver) {
                ++baseForwardResolves_;
                const auto session = sessionManager_ ? sessionManager_->getSession(sessionId) : nullptr;
                if (!session || session->playerId == 0) {
                    ++baseForwardRejections_;
                    glog().warning("Base forward rejected: session " + std::to_string(sessionId) +
                                   " has no bound player");
                    return std::uint64_t{0};
                }

                std::optional<std::string> endpoint;
                try {
                    endpoint = resolver(session->playerId);
                } catch (const std::exception& ex) {
                    ++baseForwardRejections_;
                    glog().warning("Base forward rejected: resolver failed for player " +
                                   std::to_string(session->playerId) + ": " + ex.what());
                    return std::uint64_t{0};
                }
                if (!endpoint || endpoint->empty()) {
                    ++baseForwardRejections_;
                    glog().warning("Base forward rejected: player " + std::to_string(session->playerId) +
                                   " has no current Base");
                    return std::uint64_t{0};
                }

                const auto client = baseClientForEndpoint(*endpoint);
                if (!client || !client->peerUp()) {
                    ++baseForwardRejections_;
                    glog().warning("Base forward rejected: endpoint " + *endpoint + " is unreachable");
                    return std::uint64_t{0};
                }
                const auto result = client->callAsync(
                    message,
                    std::chrono::milliseconds(kM1BaseForwardTimeoutMs),
                    [this, sessionId](std::optional<std::vector<std::uint8_t>> response) {
                        if (!response) {
                            glog().warning("Base forward timeout for session "
                                           + std::to_string(sessionId));
                            return;
                        }
                        if (messageRouter_ && messageRouter_->baseResponse()) {
                            messageRouter_->baseResponse()(sessionId, std::move(response));
                        }
                    });
                return result;
            }

            // L122 base-business direct routing: the forwarding target is
            // decided by the session route snapshot's owning Base endpoint
            // (918 base_host/base_port ← 915 landing ← the Base actually
            // dialed at login) — base business goes directly to its owning
            // Base, not through the activation-face static link. Nothing
            // declared in the snapshot (landing carried no endpoint / route
            // unresolved) = undeclared, fall back to the activation-face
            // static link (zero regression against old semantics).
            std::optional<std::string> resolvedEndpoint;
            if (const auto session = sessionManager_ ? sessionManager_->getSession(sessionId)
                                                     : nullptr;
                session && !session->routeSnapshot.baseHost.empty() &&
                session->routeSnapshot.basePort != 0) {
                resolvedEndpoint = session->routeSnapshot.baseHost + ":" +
                                   std::to_string(session->routeSnapshot.basePort);
            }
            if (resolvedEndpoint) {
                ++baseForwardResolves_;
                const auto routed = baseClientForEndpoint(*resolvedEndpoint);
                if (!routed || !routed->peerUp()) {
                    ++baseForwardRejections_;
                    glog().warning("Base forward rejected: directory endpoint " +
                                   *resolvedEndpoint + " is unreachable");
                    return std::uint64_t{0};
                }
                return routed->callAsync(
                    message,
                    std::chrono::milliseconds(kM1BaseForwardTimeoutMs),
                    [this, sessionId](std::optional<std::vector<std::uint8_t>> response) {
                        if (!response) {
                            glog().warning("Base forward timeout for session "
                                           + std::to_string(sessionId));
                            return;
                        }
                        if (messageRouter_ && messageRouter_->baseResponse()) {
                            messageRouter_->baseResponse()(sessionId, std::move(response));
                        }
                    });
            }

            if (!baseClient_) return std::uint64_t{0};
            const auto result = baseClient_->callAsync(
                message,
                std::chrono::milliseconds(kM1BaseForwardTimeoutMs),
                [this, sessionId](std::optional<std::vector<std::uint8_t>> response) {
                    if (!response) {
                        glog().warning("Base forward timeout for session "
                                       + std::to_string(sessionId));
                        return;
                    }
                    if (messageRouter_ && messageRouter_->baseResponse()) {
                        messageRouter_->baseResponse()(sessionId, std::move(response));
                    }
                });
            return result;
        },
        [this](SessionID sessionId, std::optional<std::vector<std::uint8_t>> response) {
            if (response) sendToClient(sessionId, *response);
        });

    // Start the message router
    messageRouter_->start();
    ingressServer_->setObserver(this);
    // The listen socket belongs to the real ingress (link TcpListener) — a bind failure throws,
    // same contract as the old raw-socket block.
    ingressServer_->start();

    // M1 route-resolution client surface (P4-4 batch 4): nonzero
    // directoryM1Port = dial the manager control surface; assembly failure
    // degrades (warning + no startup block), missing route resolution →
    // default-route backstop.
    if (config_.directoryM1Port != 0) {
        M1RouteClientConfig routeConfig;
        routeConfig.host = config_.directoryM1Host;
        routeConfig.port = config_.directoryM1Port;
        routeConfig.route_json = config_.worldM1RouteJson;
        routeConfig.self_name = gateway_self_name(config_.gatewayId);
        m1RouteClient_ = makeM1RouteClient(std::move(routeConfig));
        if (m1RouteClient_) {
            glog().info("Gateway M1 route client dialing " + config_.directoryM1Host
                        + ":" + std::to_string(config_.directoryM1Port));
        } else {
            glog().warning("gateway M1 route client degraded: route table unavailable ("
                           + config_.worldM1RouteJson + "), default route stays");
        }
    }

    // Base M1 activation surface (third leg of L53 login chaining):
    // nonzero baseM1Port = dial the Base PlayerStore M1 acceptance surface;
    // after admission, activate the anchor and bind the session. Assembly
    // failure degrades (warning + authentication falls back to the
    // tolerant surface — an absent surface is not an illegal session, same
    // terms as admission-surface assembly degradation).
    if (config_.baseM1Port != 0) {
        M1BaseClientConfig baseConfig;
        baseConfig.host = config_.baseM1Host;
        baseConfig.port = config_.baseM1Port;
        baseConfig.route_json = config_.worldM1RouteJson;
        baseConfig.self_name = gateway_self_name(config_.gatewayId);
        baseClient_ = makeM1BaseClient(std::move(baseConfig));
        if (baseClient_) {
            glog().info("Gateway M1 base client dialing " + config_.baseM1Host + ":"
                        + std::to_string(config_.baseM1Port));
        } else {
            glog().warning("gateway M1 base client degraded: route table unavailable ("
                           + config_.worldM1RouteJson + "), base activation off");
        }
    }

    // Drain-control acceptance surface (P4 drain batch): assembly failure
    // degrades (warning + ops unreachable, client service unaffected — same
    // terms as egress degradation).
    {
        GatewayControlConfig controlConfig;
        controlConfig.host = config_.host;
        controlConfig.port = config_.controlM1Port;
        controlConfig.route_json = config_.worldM1RouteJson;
        controlConfig.self_name = gateway_self_name(config_.gatewayId);
        controlServer_ = makeGatewayControlServer(
            std::move(controlConfig), [this](const DrainControlRequest& request) {
                return handleDrainRequest(request);
            });
        if (!controlServer_->start()) {
            glog().warning("gateway drain control face degraded: bind/route failed ("
                           + config_.worldM1RouteJson + "), drain ops unreachable");
            controlServer_.reset();
        }
    }

    running_ = true;

    acceptThread_ = std::thread(&GatewayServer::acceptNewConnections, this);

    // Start the heartbeat check thread
    heartbeatThread_ = std::thread(&GatewayServer::heartbeatCheckLoop, this);

    glog().info("Gateway server listening on " + config_.host + ":"
                + std::to_string(listenPort()));
}

void GatewayServer::setBaseResolver(
    std::function<std::optional<std::string>(PlayerID)> resolver) {
    std::lock_guard<std::mutex> guard(baseResolverMutex_);
    baseResolver_ = std::move(resolver);
}

std::uint64_t GatewayServer::baseForwardResolves() const {
    return baseForwardResolves_.load(std::memory_order_acquire);
}

std::uint64_t GatewayServer::baseForwardRejections() const {
    return baseForwardRejections_.load(std::memory_order_acquire);
}

std::shared_ptr<M1BaseClient> GatewayServer::baseClientForEndpoint(const std::string& endpoint) {
    const auto parsed = parseEndpoint(endpoint);
    if (!parsed) {
        return nullptr;
    }

    // The lock only brackets table operations; the peerUp wait and the use
    // after it returns both go through a shared owning copy — so a
    // concurrent call face during shutdown teardown does not dangle
    // (audit M1: a raw pointer once escaped after the lock was released).
    {
        std::lock_guard<std::mutex> guard(baseClientMutex_);
        const auto found = routedBaseClients_.find(endpoint);
        if (found != routedBaseClients_.end()) {
            return found->second;
        }
    }

    M1BaseClientConfig clientConfig;
    clientConfig.host = parsed->first;
    clientConfig.port = parsed->second;
    clientConfig.route_json = config_.worldM1RouteJson;
    auto client = makeM1BaseClient(std::move(clientConfig));
    if (!client || !client->start()) {
        glog().warning("gateway Base forward route degraded: endpoint " + endpoint +
                       " unavailable");
        return nullptr;
    }

    std::shared_ptr<M1BaseClient> live;
    {
        std::lock_guard<std::mutex> guard(baseClientMutex_);
        const auto existing = routedBaseClients_.find(endpoint);
        if (existing != routedBaseClients_.end()) {
            client->stop();
            live = existing->second;
        } else {
            live = std::move(client);
            routedBaseClients_.emplace(endpoint, live);
        }
    }

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(kM1BaseForwardTimeoutMs);
    while (!live->peerUp() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!live->peerUp()) {
        // Only retract the entry we wrote (peer came up late): the concurrent face may already have swapped it.
        std::lock_guard<std::mutex> clear(baseClientMutex_);
        const auto liveEntry = routedBaseClients_.find(endpoint);
        if (liveEntry != routedBaseClients_.end() && liveEntry->second == live) {
            liveEntry->second->stop();
            routedBaseClients_.erase(liveEntry);
        }
        return nullptr;
    }
    return live;
}

void GatewayServer::stop() {
    running_ = false;

    // Stop the heartbeat thread first: its timeout path interacts with the
    // ingress via the send/close handoff queue, and onClientDisconnect
    // touches forwardToWorld/forwardToBaseApp — both the router (M1
    // egress / backend channels) and the ingress must wait for it to stop
    // driving before teardown.
    if (heartbeatThread_.joinable()) {
        heartbeatThread_.join();
    }

    // Tear down the router and ingress only after the pump thread stops
    // driving (TcpClientIngressServer::stop contract: the connection table is
    // pump-thread exclusive, and cross-thread concurrent teardown is out of
    // contract; the M1 egress link surface follows the same discipline, and
    // all forwardToWorld callers live on the two threads above).
    if (acceptThread_.joinable()) {
        acceptThread_.join();
    }

    messageRouter_->stop();
    if (controlServer_) {
        controlServer_->stop();
        controlServer_.reset();
    }
    if (m1RouteClient_) {
        m1RouteClient_->stop();
        m1RouteClient_.reset();
    }
    {
        // Drain the Base-forwarding client surfaces (shared ownership: if a
        // concurrent call face still holds a copy, its callAsync after stop
        // lands on a stopped instance and returns 0, no dangling). This runs
        // before the ingress is torn down — the reply callbacks that
        // failPendingCalls reclaims synchronously can still safely go
        // through sendToClient.
        std::lock_guard<std::mutex> guard(baseClientMutex_);
        for (auto& [endpoint, client] : routedBaseClients_) {
            client->stop();
        }
        routedBaseClients_.clear();
    }
    if (baseClient_) {
        baseClient_->stop();
        baseClient_.reset();
    }
    if (ingressServer_) {
        ingressServer_->stop();
    }

    for (auto& thread : workerThreads_) {
        if (thread.joinable()) {
            thread.join();
        }
    }
    workerThreads_.clear();

    // The admission surface closes out last (all calling threads joined — in-flight admits precede the pump stopping).
    if (admissionService_) {
        admissionService_->shutdown();
    }
}

//==============================================================================
// Observation surface (connection / session counts and actual listen-port readback)
//==============================================================================

std::optional<ClientEndpoint> GatewayServer::findClientEndpoint(SessionID sessionId) const {
    if (!connectionRegistry_) {
        return std::nullopt;
    }
    return connectionRegistry_->findEndpointBySession(sessionId);
}

std::size_t GatewayServer::getRegisteredConnectionCount() const {
    return connectionRegistry_ ? connectionRegistry_->getConnectionCount() : 0;
}

std::size_t GatewayServer::getSessionCount() const {
    return sessionManager_ ? sessionManager_->getSessionCount() : 0;
}

// Actual listen port (port 0 = kernel-assigned; tests and orchestration read it back here).
std::uint16_t GatewayServer::listenPort() const {
    return ingressServer_ ? ingressServer_->listenPort() : 0;
}

std::uint16_t GatewayServer::wsListenPort() const {
#if !defined(_WIN32)
    // Assembly order (assemble_client_ingress): TCP 0, WS 1.
    if (config_.wsPort == 0 || !ingressServer_) return 0;
    const auto ports = ingressServer_->listenPorts();
    return ports.size() > 1 ? ports[1] : 0;
#else
    return 0;
#endif
}

std::uint16_t GatewayServer::wssListenPort() const {
#if !defined(_WIN32)
    // Assembly order: TCP 0, [WS], WSS — skip absent slots per config.
    if (config_.wssPort == 0 || !ingressServer_) return 0;
    const auto ports = ingressServer_->listenPorts();
    const std::size_t idx = 1 + (config_.wsPort != 0 ? 1 : 0);
    return ports.size() > idx ? ports[idx] : 0;
#else
    return 0;
#endif
}

} // namespace gateway
