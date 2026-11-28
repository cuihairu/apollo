#pragma once

#include "gateway/ingress/client_ingress_server.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace apollo::net::tls {
class TlsServerContext;
}

namespace gateway {

// WS/WSS client game ingress (L45 batch 3: todo "game gateway supports WS/WSS
// listeners coexisting with TCP"). The semantics are the same set, at the same
// layer as TcpClientIngressServer -- the ws binary message payload is a stream
// of link Frame bytes, and frame semantics / admission plane / observation
// events all reuse the TCP ingress contract (net-abstraction section 5.6, "the
// same set of semantics, the same layer", differing only in transport).
//
// Upgrade handshake (RFC 6455 section 4.2): accepted only on a valid upgrade
// whose path matches `path`; an invalid upgrade or path mismatch is always
// rejected with 400 + AdmissionRejected disconnect -- the upgrade route never
// downgrades to plain HTTP (the HTTP service's WS uses the interfaces-specific
// route, batch 4). Connections that disconnect before upgrading are not
// reported to the observer (Open is only emitted for upgraded sessions).
//
// Out-of-contract payload discipline (same as the TCP ingress): a client text
// message / a bad ws frame protocol / a netlink control frame -> disconnect,
// never silent (TransportError).
//
// Null tls = cleartext ws (TcpListener base); non-null = wss (TlsListener base,
// the context must have loaded successfully -- assembly rejects an unloaded
// context, start throws).
//
// Threading model is the same as the TCP ingress: zero internal threads, driven
// by the host pump(); send/close from any thread goes through the delivery
// queue, and all observer callbacks run on the pump thread.
//
// Windows: the link TCP base is out of the M1 batch (POSIX only) -- this factory
// falls back to a null stub on Windows (same signature, compile-time fork).
struct WsIngressConfig {
    std::string host = "0.0.0.0";
    std::uint16_t port = 0;
    std::string path = "/game";  // upgrade path criterion (mismatch = no-such-route rejection)
    apollo::net::tls::TlsServerContext* tls = nullptr;  // null = cleartext ws
    std::size_t maxConnections = 0;
    std::uint64_t connectionIdBase = 0;  // id-space base (co-installed listeners occupy disjoint ranges)
};

std::unique_ptr<ClientIngressServer> makeWsClientIngressServer(const WsIngressConfig& config);

} // namespace gateway
