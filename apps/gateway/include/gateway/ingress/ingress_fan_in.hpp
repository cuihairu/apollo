#pragma once

#include "gateway/ingress/client_ingress_server.hpp"

#include <cstdint>
#include <memory>
#include <vector>

namespace gateway {

// Multi-listener fan-in (L45 batch 3, "allow multiple listeners with cleartext
// and TLS coexisting"): N client sub-ingresses (TCP/WS/WSS) are combined into
// one ClientIngressServer -- the upper layer (GatewayServer and the observation
// plane) sees only a single ingress seam and does not know how many listeners
// sit below it.
//
// The connection-id space is partitioned into mutually exclusive ranges: each
// sub-ingress carries its own connectionIdBase, and the fan-in only routes by
// range, never remaps (ids emitted by a sub-ingress are already global ids).
// Assembly validates that ranges are disjoint and throws on overlap (otherwise
// send/close would hit the wrong ingress).
//
// send/close route to the corresponding sub-ingress by range; out-of-range ids
// are dropped (same tolerance as late operations on the TCP ingress). Sub-ingress
// observers are held by the fan-in and forwarded to the same observer -- the
// callbacks still run on the pump thread, and reentrant send/close goes through
// each sub-ingress's delivery queue (queued and emitted afterwards).
//
// Windows: this piece is transport-agnostic (each sub-ingress handles its own
// platform fork), with no compile-time fork of its own.
inline constexpr std::uint64_t kIngressFanInIdStride = std::uint64_t{1} << 40;

struct IngressFanInBinding {
    std::unique_ptr<ClientIngressServer> server;
    std::uint64_t connectionIdBase{0};  // this sub-ingress's range base (ids start at base + 1)
};

std::unique_ptr<ClientIngressServer> makeIngressFanIn(
    std::vector<IngressFanInBinding> bindings, std::uint64_t stride = kIngressFanInIdStride);

} // namespace gateway
