#pragma once

#include "gateway/ingress/client_ingress_server.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace gateway {

// M1 client ingress (net-abstraction section 5.6, "the same set of semantics,
// the same layer": the client path and the inter-process path share the link
// frame format, differing only in transport and topology). Wire format = link
// Frame (16B header + payload + CRC trailer), payload = the full
// MessageHeader+body packet (the ClientPacketDispatcher's current parsing face
// is unaware of framing). control frames are InterServerLink-specific
// (frame.hpp) -- a client sending one is an out-of-contract message, which
// disconnects rather than failing silently.
//
// Threading model: zero internal threads, driven by the host pump() (accept,
// frame receive and frame send all run on the pump thread); send/close may be
// called from any thread and land on the socket via the delivery queue on the
// pump thread; all observer callbacks run on the pump thread (events are
// queued and emitted afterwards, preventing reentrancy while walking the
// connection table).
//
// Windows: the link TCP base is out of the M1 batch (POSIX only) -- this
// factory falls back to a null stub on Windows (same signature, compile-time
// fork, no #if on the assembly surface).
//
// connectionIdBase: the base of the connection-id space (ids start at
// base + 1). With multiple listeners co-installed (TCP/WS/WSS fan-in) each
// sub-ingress occupies a mutually disjoint id range -- the upper layer routes
// send/close by id.
std::unique_ptr<ClientIngressServer> makeTcpClientIngressServer(
    std::string host, std::uint16_t port, std::size_t maxConnections = 0,
    std::uint64_t connectionIdBase = 0);

} // namespace gateway
