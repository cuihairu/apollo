#pragma once

// Link manager (net M1 core · increment 5; net-abstraction §5.7 — the unified
// reconnect surface: exponential backoff + fleet event coupling, counter-
// example BW LoggerEndpoint where every consumer hand-writes hardcoded
// reconnect logic — apollo converges it in one place, consumers only receive
// events and never write policy).
//
// Responsibility split: connector/listener are mechanisms (failure yields a
// typed callback, no retry); this class is the policy (when to redial, how
// long to back off, stop dialing on fleet death). Each named endpoint gets one
// InterServerLink plus one backoff state; dial/accept role is fixed in config
// (§5.7: no runtime negotiation).
//
// Backoff: exponential (initial ×2 capped at max), doubling only on
// consecutive dial failures; a successful connect resets it; after a
// disconnect the redial starts from initial (a disconnect ≠ a dial failure,
// conflating them would punish healthy links). Fleet coupling (G-1): death
// notification → stop dialing that endpoint + cancel the in-flight connector;
// revival notification → reset backoff + redial immediately (a dead process is
// not dialed, revival means getting a head start).
//
// passive fan-out (the first 1:N for the L4 collector): every transport
// accepted by a passive endpoint becomes its own link — staged before the
// handshake, migrated into peers after the handshake completes keyed by the
// peer's self-reported name (Hello). A duplicate name = peer reconnect
// replacing the old link. In the 1:1 case (cell collecting gateway) peers is
// always exactly one link, and when the endpoint name = expected peer name,
// link()/event face are byte-identical in value to pre-fan-out behavior.
// Consumers wire dispatch via set_peer_listener when a new peer comes online
// (route table/whitelist/handler attach to each peer link — the link object
// address is stable from then on).
//
// Zero internal threads: one pump(now_ms) tick drives all endpoints
// (connector/listener/links share the beat).

#include "apollo/net/link/interserver_link.hpp"
#include "apollo/net/link/tcp_transport.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>
#include <string>
#include <unordered_map>
#include <vector>

namespace apollo::net::link {
// Per-link snapshot (DASH-1 dashboard read-only query face; platform-agnostic
// plain data — on Windows LinkManager is an empty shell but the snapshot type
// stays visible so consumers avoid #if). tx/rx are link-layer cumulative
// accepted/dispatched frame counts (observation face, not bytes).
struct LinkSnapshot {
    std::string peer;              // peer self-reported name (active = endpoint
                                   // name; passive = peer name)
    std::string state;             // "idle"/"handshaking"/"up"/"down"
    bool tls = false;              // whether the record layer is TLS
    std::uint64_t tx = 0;          // local cumulative accepted reliable frames
                                   // (send face)
    std::uint64_t rx = 0;          // local cumulative dispatched frames
                                   // (receive face)
    std::uint64_t queued_bytes = 0;  // reliable+droppable queue bytes
                                     // (backpressure water level)
};
}  // namespace apollo::net::link

#if !defined(_WIN32)

namespace apollo::net::link {

enum class EndpointRole {
    kActive,   // dialing side (fixed in config, §5.7)
    kPassive,  // listening side (bind/listen at assembly, accept at pump)
};

struct EndpointConfig {
    std::string name;  // G-1 component name (handshake identity = Link
                       // self_name)
    std::string host;
    std::uint16_t port = 0;  // passive may be 0 = kernel-assigned (query the
                             // actual one via port())
    EndpointRole role = EndpointRole::kActive;
    std::uint32_t connect_timeout_ms = 3000;
};

struct LinkManagerConfig {
    std::string self_name;            // this process's identity (same value as
                                      // every Link's self_name)
    std::uint64_t route_version = 0;  // handshake comparison (same on all
                                      // endpoints)
    // N-1 compatibility window (sdk-contract §6): handed down per link to each
    // LinkConfig (active and passive fan-out share the same source). Empty =
    // no window.
    std::vector<std::uint64_t> compat_route_versions;
    // Process generation (§5.7): 0 = process mints its own (passed through to
    // each link; peers detect a generation change by this shared in-process
    // identifier; uniqueness boundary: see LinkConfig.authority_epoch).
    std::uint64_t authority_epoch = 0;
    std::uint32_t backoff_initial_ms = 500;
    std::uint32_t backoff_max_ms = 15000;
    // Record-layer wrapping seam (OpenSSL stays out of the link core —
    // consumers inject a factory via apollo_net_tls; nothing injected =
    // plaintext TCP, current semantics). dial_factory: after the active dial's
    // TCP connect succeeds, swap the connected raw fd for a wrapped transport
    // (TLS client record layer + link/hostname signature check);
    // accept_factory: likewise for raw fds accepted by the passive side (TLS
    // server record layer). The factory takes over fd ownership (including
    // the close responsibility on failure paths); returning nullptr = that
    // connection is void (the dial side counts it as one dial failure toward
    // backoff; the accept side drops it, no link slot is consumed).
    std::function<std::unique_ptr<ILinkTransport>(int fd, const EndpointConfig&)> dial_factory;
    std::function<std::unique_ptr<ILinkTransport>(int fd, const EndpointConfig&)> accept_factory;
};

class LinkManager {
public:
    explicit LinkManager(LinkManagerConfig config);
    ~LinkManager() = default;

    LinkManager(const LinkManager&) = delete;
    LinkManager& operator=(const LinkManager&) = delete;

    // Assembly (config-time). passive binds/listens immediately — failure
    // returns false (config errors surface at assembly time, not at runtime);
    // the first active dial happens on the first pump tick.
    bool add_endpoint(const EndpointConfig& endpoint);

    // Manager event face (exposed upward, named-endpoint projection of the
    // three §5.7 callbacks). For an active endpoint name = the endpoint name;
    // after passive fan-out name = the peer's self-reported name (identical
    // value in the 1:1 same-name case).
    void on_up(std::function<void(const std::string& name)> fn) { up_fn_ = std::move(fn); }
    void on_down(std::function<void(const std::string& name, LinkDownReason reason)> fn) {
        down_fn_ = std::move(fn);
    }
    void on_peer_restart(
        std::function<void(const std::string& name, std::uint64_t old_epoch,
                           std::uint64_t new_epoch)> fn) {
        restart_fn_ = std::move(fn);
    }

    // New-peer-online wiring point (passive fan-out consumer face): the
    // manager pump thread calls it after the peer link reaches kUp and before
    // it is placed into peers — consumers attach route table/whitelist/handler
    // here. The link object address is stable from this point on (same-name
    // replacement = old object destroyed, new object gets new callbacks).
    void set_peer_listener(std::function<void(InterServerLink& peer)> fn) {
        peer_fn_ = std::move(fn);
    }

    // Fleet events (G-1 coupling). now_ms is an explicit parameter — the
    // event timestamp belongs to the caller, the manager does not read the
    // clock itself (same discipline as the injected pump).
    void notify_fleet_down(const std::string& name, std::uint64_t now_ms);
    void notify_fleet_up(const std::string& name, std::uint64_t now_ms);

    // Host pump: one tick for all endpoints (dial state machine / accept /
    // link pump).
    void pump(std::uint64_t now_ms);

    // Link lookup: active endpoint name → local link; passive → that peer's
    // link (looked up directly by the peer's self-reported name, falling back
    // to the endpoint name with a single peer — the two are the same value in
    // the 1:1 case, semantically continuous with pre-fan-out behavior).
    // Returns nullptr when not online.
    InterServerLink* link(const std::string& name);
    std::uint16_t endpoint_port(const std::string& name) const;  // passive actual port

    // Per-link snapshots (DASH-1 dashboard read-only query face): all
    // endpoints in config order, one entry per active endpoint and one per
    // online passive peer; staging during the handshake is not counted (no
    // peer name yet). tls is read from the transport record-layer flag.
    std::vector<LinkSnapshot> snapshot_links() const;

    // Observation face: dial attempt counter (shared by backoff tests and
    // ops visibility); for passive endpoints, the number of registered peers
    // and handshake failures (magic/version mismatch/handshake timeout —
    // assembly-level faults surfacing).
    std::uint64_t dial_attempts(const std::string& name) const;
    std::size_t peer_count(const std::string& endpoint) const;
    std::uint64_t handshake_failures(const std::string& endpoint) const;

private:
    struct Managed {
        EndpointConfig config;
        LinkConfig link_config;  // link assembly parameters (shared
                                 // self/route_version/epoch)
        // active face, single link (the passive link family lives in
        // staging/peers)
        std::unique_ptr<InterServerLink> link;
        // active face
        TcpConnector connector;
        bool dialing = false;          // connector in flight
        bool down_pending = false;     // disconnect awaiting scheduling (the
                                       // pump tick takes now to schedule the
                                       // initial backoff)
        std::uint64_t next_dial_ms = 0;  // 0 = dialable immediately
        std::uint32_t consecutive_failures = 0;
        std::uint64_t attempts = 0;
        // passive fan-out face: staged before the handshake, migrated into
        // peers by peer name once the handshake completes
        std::vector<std::unique_ptr<InterServerLink>> staging;
        std::unordered_map<std::string, std::unique_ptr<InterServerLink>> peers;
        TcpListener listener;
        std::uint64_t handshake_failures = 0;
        // fleet
        bool fleet_up = true;
        Managed(const EndpointConfig& cfg, const LinkManagerConfig& mc);
    };

    void wire_sink(Managed& m);
    void wire_peer_sink(InterServerLink& peer);
    void pump_active(Managed& m, std::uint64_t now_ms);
    void pump_passive(Managed& m, std::uint64_t now_ms);
    void schedule_backoff(Managed& m, std::uint64_t now_ms);
    // Race-window backstop: a same-name link still in staging whose handshake
    // finished (kUp) but has not been migrated into the registry (used by
    // link()).
    InterServerLink* find_staging_peer(Managed& m, const std::string& name);
    // Swap a raw TCP transport for a record-layer wrapper (no factory injected
    // = returned as-is; rejected or no fd = nullptr).
    std::unique_ptr<ILinkTransport> wrap_with(
        const std::function<std::unique_ptr<ILinkTransport>(int, const EndpointConfig&)>& factory,
        std::unique_ptr<ILinkTransport> raw, const EndpointConfig& cfg);

    LinkManagerConfig config_;
    std::vector<std::unique_ptr<Managed>> endpoints_;  // order-preserving
                                                       // (deterministic pump
                                                       // order)
    std::unordered_map<std::string, Managed*> by_name_;

    std::function<void(const std::string&)> up_fn_;
    std::function<void(const std::string&, LinkDownReason)> down_fn_;
    std::function<void(const std::string&, std::uint64_t, std::uint64_t)> restart_fn_;
    std::function<void(InterServerLink&)> peer_fn_;  // new-peer-online wiring
                                                     // point (fan-out)
};

}  // namespace apollo::net::link

#endif  // !_WIN32