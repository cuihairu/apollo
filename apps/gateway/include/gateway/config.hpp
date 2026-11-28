#pragma once

#include <string>
#include <cstdint>

#ifndef APOLLO_GATEWAY_CONTRACT_ROUTE_JSON
#define APOLLO_GATEWAY_CONTRACT_ROUTE_JSON ""
#endif

namespace gateway {

struct GatewayConfig {
    // Listen configuration
    std::string host = "0.0.0.0";
    uint16_t port = 8888;

    // Client ingress multi-listening (L45 batch item 3): WS/WSS additional
    // listeners coexisting with the plaintext TCP main ingress (same wire form;
    // a ws binary payload = a link Frame). 0 = off. Upgrade path judged by
    // wsPath (a miss = no-such-route rejection).
    std::uint16_t wsPort = 0;
    std::uint16_t wssPort = 0;
    std::string wsPath = "/game";

    // WSS credentials (PEM certificate chain + private key; required when
    // wssPort is not 0 — a missing one fails startup, never silently degrades
    // to plaintext. Credentials are supplied by deployment; the mechanism does
    // not generate them, §5.9).
    std::string tlsCertPath;
    std::string tlsKeyPath;

    // Backend service addresses (the ChatApp item was removed: the fleet runs
    // no chat process, P3-4 prescription item 3)
    std::string loginAppUrl = "tcp://127.0.0.1:9001";
    std::string worldUrl = "tcp://127.0.0.1:9100";  // can be multiple

    // WorldApp M1 egress (2b-iii): the InterServerLink active endpoint connects directly to the WorldApp M1 receiver
    std::string worldM1Host = "127.0.0.1";
    std::uint16_t worldM1Port = 9101;
    std::string worldM1RouteJson = APOLLO_GATEWAY_CONTRACT_ROUTE_JSON;

    // Login M1 admission face (P4-4 batch item 1): the active endpoint dials
    // the login admission face; 0 = face closed (admission degrades to the
    // tolerant face: it only rejects empty tickets); the route table and the
    // cell egress share the contract table
    std::string loginM1Host = "127.0.0.1";
    std::uint16_t loginM1Port = 0;

    // Manager M1 control plane (P4-4 batch item 4): the active endpoint dials
    // the manager control plane (ResolveRoute route resolution); 0 = face
    // closed (route resolution absent → the default route backs it)
    std::string directoryM1Host = "127.0.0.1";
    std::uint16_t directoryM1Port = 0;

    // Base M1 activation face (L53 login chain, third link: Base activates via
    // the database): admitted sessions activate the player anchor through this
    // face (PlayerStore loads the Anchor) and bind the session id.
    // 0 = face closed (legacy semantics: binding the player on admission
    // pass); non-0 and assembled but with activation/binding failed =
    // authentication rejection (face present = the error becomes visible, same
    // contract as the login admission face). The route table and the cell
    // egress share the contract table.
    std::string baseM1Host = "127.0.0.1";
    std::uint16_t baseM1Port = 0;

    // Process identity (the second hop of the Base activation chain writes
    // SessionBinding.gateway_id; 0 = unconfigured)
    std::uint32_t gatewayId = 0;

    // Drain control admission face (P4 drain batch): the ops dial-in face
    // (contract 954/955, fleetctl drain); 0 = kernel-assigned (query
    // drainControlPort for the actual port). The route table and the cell
    // egress share the contract table. Bind failure degrades (warning + ops
    // unreachable, does not block startup — the port-collision scenario).
    std::uint16_t controlM1Port = 9106;

    // Session configuration
    int sessionTimeoutMs = 30000;       // disconnect after 30s without heartbeat

    // Session continuous retention window (L53 disconnect-reconnect): how many
    // milliseconds an authenticated session is retained after dropping; a
    // reconnect within the window (possibly across TCP/WS transports) carrying
    // the old session id restores the same session; only when the window
    // expires is the session destroyed and a delayed disconnect notice
    // delivered. 0 = window closed (legacy semantics: destroy on drop).
    std::int64_t sessionRetentionMs = 30000;

    // Performance configuration
    int maxConnections = 10000;

    // Heartbeat configuration
    int heartbeatCheckIntervalMs = 1000; // server check interval

    // Internal-state dashboard (gateway-dimension page; reuses the world_app
    // DashboardResponder transport face + html override. 0 = not assembled,
    // off by default)
    std::string dashboardHost = "127.0.0.1";
    std::uint16_t dashboardPort = 0;
    std::string dashboardToken;

};

} // namespace gateway
