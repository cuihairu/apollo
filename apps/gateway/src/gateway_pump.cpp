#include "gateway/gateway_server.hpp"
#include "gateway_server_detail.hpp"
#include <chrono>
#include <thread>

//==============================================================================
// Host pump surface (gateway_server split unit: pump loop / metrics
// advancement / drain state machine)
//==============================================================================

namespace gateway {

namespace {

// Library-side log outlet (single definition in server_detail, forwarded by
// this unit — definition lives in gateway_server.cpp)
apollo::core::log::Logger& glog() {
    return server_detail::glog();
}

// Monotone milliseconds (the drain-deadline clock — both the accept point
// (handleDrainRequest) and the advancement (drain_pump) run on the pump
// thread, so both read the same clock with no race).
std::uint64_t steady_now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}
} // namespace

void GatewayServer::acceptNewConnections() {
    // Host pump loop (net M1 seam discipline: mechanism has zero internal
    // threads): accept / frame read / frame write / M1 egress advancement all
    // pass on this thread by ticks, decoupled from the cross-thread send/close
    // surface via the ingress handoff queue.
    while (running_) {
        const auto now_ms = steady_now_ms();
        ingressServer_->pump();
        messageRouter_->pump();
        if (controlServer_) {
            controlServer_->pump(now_ms);
        }
        drain_pump(now_ms);
        if (pumpHook_) {
            pumpHook_(now_ms);
        }
        recordMetrics();
        ++pumpTicks_;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void GatewayServer::recordMetrics() {
    auto& registry = apollo::core::metrics::MetricRegistry::instance();
    registry.gauge("gateway_sessions")
        .store(static_cast<std::int64_t>(sessionManager_->getSessionCount()));
    if (auto* egress = messageRouter_->egress(); egress != nullptr) {
        // The pending correlation ledger is host-pump-thread read only
        // (m1_egress thread discipline) — legal on this tick.
        registry.gauge("gateway_pending_acks")
            .store(static_cast<std::int64_t>(egress->pendingAcks()));
        // Egress counters are process-lifetime monotonic atomics — advanced
        // incrementally (for Prometheus rate() consumption).
        counter_advance_to(gatewayIntentsSentTotal_, lastIntentsSent_,
                           egress->sentIntents());
        counter_advance_to(gatewayIntentsAckedTotal_, lastIntentsAcked_,
                           egress->ackedIntents());
        counter_advance_to(gatewayIntentsFailedTotal_, lastIntentsFailed_,
                           egress->failedAcks());
        counter_advance_to(gatewayIntentsTimedOutTotal_, lastIntentsTimedOut_,
                           egress->timedOutIntents());
        counter_advance_to(gatewayIntentsUnforwardableTotal_, lastIntentsUnforwardable_,
                           egress->unforwardableFrames());
        counter_advance_to(gatewayIntentsDroppedTotal_, lastIntentsDropped_,
                           egress->droppedSends());
    }
}

DrainStatus GatewayServer::handleDrainRequest(const DrainControlRequest& request) {
    switch (request.op) {
        case 1: {  // begin: close the listener to stop new connections + start a deadline (idempotent: re-entry while draining only tightens the deadline)
            if (drain_state_.load(std::memory_order_acquire) == kDrainServing) {
                ingressServer_->beginDrain();
                drain_state_.store(kDrainDraining, std::memory_order_release);
                glog().info("gateway drain begun: new connections refused, "
                            "existing connections served");
            }
            if (request.deadline_s != 0) {
                const auto deadline_ms =
                    steady_now_ms()
                    + static_cast<std::uint64_t>(request.deadline_s) * 1000U;
                drain_deadline_ms_ = drain_deadline_ms_ == 0
                                         ? deadline_ms
                                         : std::min(drain_deadline_ms_, deadline_ms);
            }
            break;
        }
        case 2:
            break;  // status: land the snapshot directly
        default:
            return DrainStatus{false, drainState(), 0,
                               "unknown op " + std::to_string(request.op)};
    }
    DrainStatus st;
    st.ok = true;
    st.state = drainState();
    st.active_connections = ingressServer_->activeConnections();
    if (st.state == kDrainDrained) {
        st.detail = drain_detail_;
    } else if (st.state == kDrainDraining) {
        st.detail = "draining: " + std::to_string(st.active_connections)
                    + " active connections served";
    } else {
        st.detail = "serving";
    }
    return st;
}

void GatewayServer::drain_pump(std::uint64_t now_ms) {
    if (drain_state_.load(std::memory_order_acquire) != kDrainDraining) {
        return;
    }
    if (ingressServer_->activeConnections() == 0) {
        enter_drained("drained: all client connections left");
        return;
    }
    if (drain_deadline_ms_ != 0 && now_ms >= drain_deadline_ms_) {
        // Forced stop: still online at the deadline — close every line
        // (close goes through the handoff queue and the pump thread lands it
        // on the socket) then enter the terminal state. Forced stop means
        // in-flight client work is dropped and the client recovers via the
        // disconnect-reconnect surface; the count is made visible in the log
        // and status detail (never silent).
        const auto ids = ingressServer_->connectionIds();
        for (const auto id : ids) {
            ingressServer_->close(id, DisconnectReason::NormalClose);
        }
        enter_drained("drained: deadline reached, " + std::to_string(ids.size())
                      + " connections force-closed");
    }
}

void GatewayServer::enter_drained(const std::string& detail) {
    drain_detail_ = detail;
    drain_state_.store(kDrainDrained, std::memory_order_release);
    glog().info("gateway " + detail);
}

} // namespace gateway
