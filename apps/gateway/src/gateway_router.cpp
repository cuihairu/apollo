#include "gateway/gateway_server.hpp"
#include "gateway_server_detail.hpp"
#include <chrono>

//==============================================================================
// MessageRouter implementation (gateway_server split unit: M1 egress assembly
// / World and Base forwarding / 939 client-downstream outlet)
//==============================================================================

namespace gateway {

namespace {

// Library-side log outlet (single definition in server_detail, forwarded by
// this unit — definition lives in gateway_server.cpp)
apollo::core::log::Logger& glog() {
    return server_detail::glog();
}

} // namespace

MessageRouter::MessageRouter(const GatewayConfig& config)
    : config_(config) {
}

MessageRouter::~MessageRouter() {
    stop();
}

void MessageRouter::start() {
    if (running_) return;

    // The cell face swaps in the M1 egress (2b-iii): a missing route table =
    // egress degraded (warning + empty stub, world forwarding lands anyway),
    // no startup block — prescription 1 terms. Whether a cell is offline is
    // not judged here; an active endpoint brings its own backoff reconnect.
    M1EgressConfig egressConfig;
    egressConfig.host = config_.worldM1Host;
    egressConfig.port = config_.worldM1Port;
    egressConfig.route_json = config_.worldM1RouteJson;
    // This gateway's identity (multi-gateway batch: self_name / request-id
    // base derive from it; single-gateway default 0 = compatibility).
    egressConfig.gateway_id = config_.gatewayId;
    m1Egress_ = makeM1Egress(std::move(egressConfig));
    if (!m1Egress_->start()) {
        glog().warning("gateway WorldApp M1 egress degraded: route table unavailable ("
                       + config_.worldM1RouteJson + "), WorldApp forwarding disabled");
        m1Egress_.reset();
    }

    if (m1Egress_ && deliverToClient_) {
        setDeliverToClient(deliverToClient_);
    }
    // Route-invalidation outlet (assembled before start → reinstalled once
    // the egress is built late, same ordering as setDeliverToClient).
    if (m1Egress_ && routeInvalidate_) {
        setRouteInvalidate(routeInvalidate_);
    }

    running_ = true;
}

void MessageRouter::stop() {
    running_ = false;
    if (m1Egress_) {
        m1Egress_->stop();
        m1Egress_.reset();
    }
    // Detach the host callbacks (audit M1 stop drain surface): the Base
    // forwarding / response faces go through the host gateway's session
    // table and ingress-thread landing surface, so a late forwardToBaseApp
    // call after shutdown must be lazy (discard when the face is absent) and
    // must not re-enter the host reference surface. deliverToClient_ is not
    // detached here — it is triggered only by this router's own M1 egress
    // pump (already torn down with m1Egress_ at stop), and the start contract
    // preserves a downstream outlet assembled by the host before start.
    forwardToBase_ = nullptr;
    baseResponse_ = nullptr;
}

void MessageRouter::pump() {
    if (!m1Egress_) {
        return;
    }
    m1Egress_->pump(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
}

void MessageRouter::forwardToWorld(
    SessionID sessionId,
    const RouteSnapshot& routeSnapshot,
    const std::vector<uint8_t>& message
) {
    if (!m1Egress_) {
        glog().warning("Gateway dropped world message for session "
                       + std::to_string(sessionId) + " (M1 egress degraded)");
        return;
    }
    // Route hints (multi-cell batch): map the RouteSnapshot's current
    // cell/space into the 932 envelope — the World manager routes simulation
    // input to the current cell by space ownership (0 = not carried, fall
    // back to the first ready one).
    if (!m1Egress_->forwardIntent(sessionId, message, routeSnapshot.spaceId,
                                  routeSnapshot.cellId, routeSnapshot.cellHost,
                                  routeSnapshot.cellPort)) {
        // Unforwardable (not one of the five intent families — e.g. a
        // disconnect notification; the cell-aware surface closes out in a
        // later contract batch)
        glog().info("Gateway dropped unforwardable world message for session "
                    + std::to_string(sessionId));
    }
}

void MessageRouter::forwardToBaseApp(SessionID sessionId, const std::vector<uint8_t>& message) {
    if (!forwardToBase_) {
        glog().info("Gateway dropped base message for session "
                    + std::to_string(sessionId) + " (base forwarding face absent)");
        return;
    }
    if (forwardToBase_(sessionId, message) == 0) {
        glog().info("Gateway dropped base message for session "
                    + std::to_string(sessionId) + " (base transport unavailable)");
    }
}

void MessageRouter::setBaseForwarding(
    std::function<std::uint64_t(SessionID, const std::vector<std::uint8_t>&)> forward,
    BaseResponseFn onResponse) {
    forwardToBase_ = std::move(forward);
    baseResponse_ = std::move(onResponse);
}

void MessageRouter::setDeliverToClient(
    std::function<void(SessionID, const std::vector<uint8_t>&)> fn) {
    // Keep the outlet the host set before start; it must also be reassembled
    // after a router restart.
    deliverToClient_ = std::move(fn);
    // 939 downstream outlet: M1 egress decodes fields → this callback (host
    // pump thread) → ingress handoff queue. The closure is not installed when
    // the egress is degraded — a World return then only lands in observability
    // counters.
    if (!m1Egress_) {
        return;
    }
    m1Egress_->setClientDeliver(
        [fn = deliverToClient_](std::uint64_t session_id, std::uint32_t /*gateway_id*/,
                             const std::vector<std::uint8_t>& payload) {
            if (fn) fn(session_id, payload);
        });
}

void MessageRouter::setRouteInvalidate(RouteInvalidateFn fn) {
    // Route-invalidation outlet (2001 response → the host voids the session
    // route cache). The closure is not installed when the egress is degraded
    // — with no M1 link there is no 2001 source, and the host-side cache
    // re-resolution surface is unaffected.
    routeInvalidate_ = std::move(fn);
    if (!m1Egress_) {
        return;
    }
    m1Egress_->setRouteInvalidate(
        [fn = routeInvalidate_](std::uint64_t session_id) {
            if (fn) fn(session_id);
        });
}

RouteSnapshot MessageRouter::buildDefaultRoute() const {
    RouteSnapshot routeSnapshot;
    routeSnapshot.worldId = 1;
    routeSnapshot.mapId = 1;
    routeSnapshot.instanceId = 1;
    routeSnapshot.spaceId = 1;
    routeSnapshot.routeVersion = 1;
    // Keep the route name entry (the route-resolution surface and snapshot
    // consumers still mark the world landing point by url); the M1 egress
    // connects directly to a single endpoint (cellId=0 = no hint carried) —
    // the World manager routes by space ownership (spaceId hint into the 932
    // envelope), falling back to the first ready one with no servable
    // ownership.
    routeSnapshot.worldServerUrl = config_.worldUrl;
    return routeSnapshot;
}

} // namespace gateway
