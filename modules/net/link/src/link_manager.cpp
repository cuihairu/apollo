#include "apollo/net/link/link_manager.hpp"

#include <algorithm>

#if !defined(_WIN32)

namespace apollo::net::link {

LinkManager::Managed::Managed(const EndpointConfig& cfg, const LinkManagerConfig& mc)
    : config(cfg) {
    link_config.self_name = mc.self_name;
    link_config.route_version = mc.route_version;
    link_config.compat_route_versions = mc.compat_route_versions;
    link_config.authority_epoch = mc.authority_epoch;
    // Active-role links are built here; the passive link family is built per
    // peer by pump (fan-out).
    if (cfg.role == EndpointRole::kActive) {
        link = std::make_unique<InterServerLink>(link_config);
    }
}

LinkManager::LinkManager(LinkManagerConfig config) : config_(std::move(config)) {}

bool LinkManager::add_endpoint(const EndpointConfig& endpoint) {
    if (endpoint.name.empty() || by_name_.count(endpoint.name) != 0) {
        return false;
    }
    auto m = std::make_unique<Managed>(endpoint, config_);
    if (m->config.role == EndpointRole::kPassive) {
        if (!m->listener.start(m->config.host, m->config.port)) {
            return false;  // Configuration errors surface at assembly time
        }
    }
    wire_sink(*m);
    by_name_.emplace(m->config.name, m.get());
    endpoints_.push_back(std::move(m));
    return true;
}

void LinkManager::wire_sink(Managed& m) {
    if (!m.link) {
        return;  // Passive endpoints have no local link (fan-out face); events go through wire_peer_sink
    }
    LinkEventSink sink;
    const std::string name = m.config.name;
    sink.on_up = [this, name]() {
        if (up_fn_) {
            up_fn_(name);
        }
    };
    sink.on_down = [this, name](LinkDownReason reason) {
        if (Managed* m = by_name_[name]) {
            m->down_pending = true;  // Redial scheduling happens on the pump tick (callbacks have no clock)
        }
        if (down_fn_) {
            down_fn_(name, reason);
        }
    };
    sink.on_peer_restart = [this, name](std::uint64_t old_epoch, std::uint64_t new_epoch) {
        if (restart_fn_) {
            restart_fn_(name, old_epoch, new_epoch);
        }
    };
    m.link->set_sink(std::move(sink));
}

// Peer link events (fan-out face): the on-line assembly hook is attached at
// link on_up — after handle_hello sets kUp, the same pump's read batch may
// immediately carry business frames delivered by the peer, so assembly must
// already be in place before dispatch (installing at migration time is too
// late); on disconnect, accounting uses the peer's self-reported name (a link
// broken during handshake has no name, is not accounted, and goes through the
// handshake_failures counter).
void LinkManager::wire_peer_sink(InterServerLink& peer) {
    LinkEventSink sink;
    sink.on_up = [this, &peer]() {
        if (peer_fn_) {
            peer_fn_(peer);
        }
    };
    sink.on_down = [this, &peer](LinkDownReason reason) {
        if (down_fn_ && !peer.peer_name().empty()) {
            down_fn_(peer.peer_name(), reason);
        }
    };
    sink.on_peer_restart = [this, &peer](std::uint64_t old_epoch, std::uint64_t new_epoch) {
        if (restart_fn_ && !peer.peer_name().empty()) {
            restart_fn_(peer.peer_name(), old_epoch, new_epoch);
        }
    };
    peer.set_sink(std::move(sink));
}

void LinkManager::notify_fleet_down(const std::string& name, std::uint64_t /*now_ms*/) {
    auto it = by_name_.find(name);
    if (it == by_name_.end()) {
        return;
    }
    Managed& m = *it->second;
    m.fleet_up = false;  // Never dial a dead process; cancel any in-flight connector as well
    if (m.dialing) {
        m.connector.cancel();
        m.dialing = false;
    }
}

void LinkManager::notify_fleet_up(const std::string& name, std::uint64_t now_ms) {
    auto it = by_name_.find(name);
    if (it == by_name_.end()) {
        return;
    }
    Managed& m = *it->second;
    m.fleet_up = true;
    m.consecutive_failures = 0;  // Revival jumps the gun: reset backoff and redial immediately
    m.next_dial_ms = now_ms;
}

void LinkManager::pump(std::uint64_t now_ms) {
    for (auto& ep : endpoints_) {
        Managed& m = *ep;
        switch (m.config.role) {
            case EndpointRole::kActive:
                // Links are always pumped (peer death must surface via EOF or
                // heartbeat); the fleet gate only governs dialing.
                pump_active(m, now_ms);
                break;
            case EndpointRole::kPassive: {
                // Every accepted transport becomes its own link (fan-out; a
                // peer redial replaces the old link with a same-named new one,
                // see pump_passive). When accept_factory is set, swap the raw
                // fd for a record-layer wrapper (TLS); connections rejected by
                // the wrapper are dropped and occupy no slot.
                while (auto transport = m.listener.accept()) {
                    auto wrapped =
                        wrap_with(config_.accept_factory, std::move(transport), m.config);
                    if (wrapped == nullptr) {
                        continue;
                    }
                    auto peer = std::make_unique<InterServerLink>(m.link_config);
                    wire_peer_sink(*peer);
                    peer->attach(std::move(wrapped), now_ms);
                    m.staging.push_back(std::move(peer));
                }
                pump_passive(m, now_ms);
                break;
            }
        }
    }
}

void LinkManager::pump_passive(Managed& m, std::uint64_t now_ms) {
    // Advance staging: links that finish the handshake migrate into peers
    // (consumer dispatch is assembled before migration — the link object's
    // address becomes stable from then on); a disconnect during handshake =
    // an assembly-level failure (magic/version mismatch or handshake timeout).
    for (auto it = m.staging.begin(); it != m.staging.end();) {
        auto& peer = *it;
        if (!peer->pump(now_ms)) {
            ++m.handshake_failures;
            it = m.staging.erase(it);
            continue;
        }
        if (peer->state() == LinkState::kUp) {
            const std::string name = peer->peer_name();
            if (m.peers.erase(name) != 0 && down_fn_) {
                // Same-name replacement: account for the old link retiring
                // (peer redial race or duplicate configured name — unacked
                // reliable traffic on the old link is not carried forward; the
                // upper layer treats it as a disconnect).
                down_fn_(name, LinkDownReason::kLocalClose);
            }
            if (up_fn_) {
                up_fn_(name);  // Assembly (peer_fn_) already completed on the same tick at link on_up
            }
            m.peers.emplace(name, std::move(peer));
            it = m.staging.erase(it);
        } else {
            ++it;
        }
    }
    // Already-up peers: remove on disconnect (the down event is already
    // accounted for by the link sink).
    for (auto it = m.peers.begin(); it != m.peers.end();) {
        if (it->second->pump(now_ms)) {
            ++it;
        } else {
            it = m.peers.erase(it);
        }
    }
}

void LinkManager::pump_active(Managed& m, std::uint64_t now_ms) {
    if (m.down_pending) {
        m.down_pending = false;
        m.next_dial_ms = now_ms + config_.backoff_initial_ms;  // Redials after a disconnect start from the initial backoff
    }

    // Wrap up any dial in flight.
    if (m.dialing) {
        const auto r = m.connector.pump(now_ms);
        if (r == TcpConnector::PumpResult::kConnected) {
            auto transport = wrap_with(config_.dial_factory, m.connector.take_transport(),
                                       m.config);
            m.dialing = false;
            if (transport == nullptr) {
                // The record layer rejected it (e.g. TLS assembly failure):
                // count one dial failure and use the same backoff; do not
                // leave a half-connected state.
                if (m.consecutive_failures < ~std::uint32_t{0}) {
                    ++m.consecutive_failures;
                }
                schedule_backoff(m, now_ms);
                return;
            }
            m.link->attach(std::move(transport), now_ms);
            m.consecutive_failures = 0;  // Connected: reset backoff
        } else if (r == TcpConnector::PumpResult::kFailed) {
            m.connector.cancel();
            m.dialing = false;
            if (m.consecutive_failures < ~std::uint32_t{0}) {
                ++m.consecutive_failures;
            }
            schedule_backoff(m, now_ms);  // Exponential backoff (capped); the gate below lets it through when due
        }
    }

    const bool link_live =
        m.link->state() == LinkState::kUp || m.link->state() == LinkState::kHandshaking;
    if (m.dialing || link_live) {
        m.link->pump(now_ms);
        return;
    }

    // Not connected: dial as soon as backoff expires; fleet death gates the
    // start of a dial (wrapping up one already in flight is unaffected —
    // notify_fleet_down has already cancelled the in-flight connector).
    if (m.fleet_up && now_ms >= m.next_dial_ms) {
        if (m.connector.start(m.config.host, m.config.port, m.config.connect_timeout_ms,
                              now_ms)) {
            m.dialing = true;
            ++m.attempts;
        } else {
            // Assembly-level failure (name resolution): count one failure and
            // use the same backoff.
            if (m.consecutive_failures < ~std::uint32_t{0}) {
                ++m.consecutive_failures;
            }
            schedule_backoff(m, now_ms);
        }
    }
}

std::unique_ptr<ILinkTransport> LinkManager::wrap_with(
    const std::function<std::unique_ptr<ILinkTransport>(int, const EndpointConfig&)>& factory,
    std::unique_ptr<ILinkTransport> raw, const EndpointConfig& cfg) {
    if (raw == nullptr) {
        return nullptr;
    }
    if (!factory) {
        return raw;  // No factory injected = plaintext TCP (current semantics)
    }
    // take_transport()/accept() always yield TcpTransport (this module's
    // base) — once the fd is handed over, the wrapper factory takes ownership
    // (including the duty to close it on failure paths).
    auto* tcp = static_cast<TcpTransport*>(raw.get());
    const int fd = tcp->releaseFd();
    if (fd < 0) {
        return nullptr;
    }
    return factory(fd, cfg);
}

void LinkManager::schedule_backoff(Managed& m, std::uint64_t now_ms) {
    const std::uint64_t shift = m.consecutive_failures - 1;
    const std::uint64_t backoff =
        std::min<std::uint64_t>(config_.backoff_initial_ms << (shift < 16 ? shift : 16),
                                config_.backoff_max_ms);
    m.next_dial_ms = now_ms + backoff;
}

InterServerLink* LinkManager::find_staging_peer(Managed& m, const std::string& name) {
    // Links that finished the handshake (kUp) but have not migrated into peers
    // yet (read-batch race window: a business frame can follow HELLO in the
    // same read batch — dispatch happens inside the staging pump, when a
    // name-based lookup in peers misses; see the wire_peer_sink note). The
    // link object's address does not move with unique_ptr migration, so the
    // return semantics match a registered peer; links still handshaking
    // (unnamed) do not count.
    for (auto& s : m.staging) {
        if (s->state() == LinkState::kUp && s->peer_name() == name) {
            return s.get();
        }
    }
    return nullptr;
}

InterServerLink* LinkManager::link(const std::string& name) {
    // If the endpoint name matches: active → the local link; passive → first
    // look up directly by the peer's self-reported name (fan-out face: when
    // the endpoint name and peer name coincide, disambiguate by name in
    // multi-peer setups instead of refusing — otherwise the second peer link
    // to come up would swallow all endpoint-name-based receipts), then fall
    // back to the single peer (in 1:1 setups endpoint name = peer name).
    auto it = by_name_.find(name);
    if (it != by_name_.end()) {
        Managed& m = *it->second;
        if (m.config.role == EndpointRole::kActive) {
            return m.link.get();
        }
        if (auto p = m.peers.find(name); p != m.peers.end()) {
            return p->second.get();  // Peer self-reported name equals the endpoint name: exact name disambiguation
        }
        if (m.peers.size() == 1) {
            return m.peers.begin()->second.get();
        }
        if (auto* s = find_staging_peer(m, name)) {
            return s;  // Race-window backstop (1:1 setup with dispatch in the same read batch)
        }
        return nullptr;
    }
    // Direct lookup by the peer's self-reported name (fan-out face: the peer
    // name is not an endpoint name, so search each passive endpoint).
    for (auto& ep : endpoints_) {
        if (ep->config.role != EndpointRole::kPassive) {
            continue;
        }
        if (auto p = ep->peers.find(name); p != ep->peers.end()) {
            return p->second.get();
        }
        if (auto* s = find_staging_peer(*ep, name)) {
            return s;  // Fan-out same-tick race-window backstop
        }
    }
    return nullptr;
}

std::uint16_t LinkManager::endpoint_port(const std::string& name) const {
    auto it = by_name_.find(name);
    return it == by_name_.end() ? 0 : it->second->listener.port();
}

std::uint64_t LinkManager::dial_attempts(const std::string& name) const {
    auto it = by_name_.find(name);
    return it == by_name_.end() ? 0 : it->second->attempts;
}

std::size_t LinkManager::peer_count(const std::string& endpoint) const {
    auto it = by_name_.find(endpoint);
    return it == by_name_.end() ? 0 : it->second->peers.size();
}

std::uint64_t LinkManager::handshake_failures(const std::string& endpoint) const {
    auto it = by_name_.find(endpoint);
    return it == by_name_.end() ? 0 : it->second->handshake_failures;
}

std::vector<LinkSnapshot> LinkManager::snapshot_links() const {
    std::vector<LinkSnapshot> out;
    const auto state_name = [](LinkState s) {
        switch (s) {
            case LinkState::kIdle: return "idle";
            case LinkState::kHandshaking: return "handshaking";
            case LinkState::kUp: return "up";
            case LinkState::kDown: return "down";
        }
        return "unknown";
    };
    for (const auto& ep : endpoints_) {
        const Managed& m = *ep;
        if (m.config.role == EndpointRole::kActive) {
            LinkSnapshot s;
            s.peer = m.config.name;
            s.state = state_name(m.link->state());
            s.tls = m.link->isTls();
            s.tx = m.link->stats().reliable_queued;
            s.rx = m.link->stats().dispatched;
            s.queued_bytes = m.link->queued_bytes();
            out.push_back(std::move(s));
        }
        for (const auto& [name, peer] : m.peers) {
            LinkSnapshot s;
            s.peer = name;
            s.state = state_name(peer->state());
            s.tls = peer->isTls();
            s.tx = peer->stats().reliable_queued;
            s.rx = peer->stats().dispatched;
            s.queued_bytes = peer->queued_bytes();
            out.push_back(std::move(s));
        }
    }
    return out;
}

}  // namespace apollo::net::link

#endif  // !_WIN32
