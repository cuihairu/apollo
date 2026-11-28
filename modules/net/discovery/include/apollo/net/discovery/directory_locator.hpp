#pragma once

// Directory discovery bootstrap (G-1 batch E — the discovery layer, §7 "UDP
// broadcast discovery (cross-machine topology discovery)"; the minimal
// counterpart of the KBE machine.cpp UDP broadcast-reply precedent).
//
// The bootstrap path for a process that does not yet know the directory
// (machined) endpoint at startup:
//   1. send_query: send a Query to the broadcast address (service_port
//      carries the **reply port** — the port the requester receives the
//      Advertise on);
//   2. collect_reply: wait for one Advertise on the reply feed → directory
//      endpoint (host = the responder's source address, port = the packet's
//      service_port = the directory's packet-receive port).
// locate() = the blocking retry combination of the two steps (for real
// process startup bootstrap; single-threaded tests drive both sides via the
// two-step primitives).
//
// Broadcast terms: the directed-broadcast/subnet-broadcast address is given
// by the caller (deployment configuration layer; the skeleton phase does no
// subnet-mask derivation). transport must already be enable_broadcast.

#include "discovery.hpp"
#include "udp_transport.hpp"

#include <cstdint>
#include <string>

namespace apollo::net::discovery {

// Directory endpoint (machined packet-receive port)
struct DirectoryEndpoint {
    std::string host;
    std::uint16_t port = 0;

    [[nodiscard]] bool is_valid() const noexcept {
        return port != 0;
    }
};

class DirectoryLocator {
public:
    DirectoryLocator() = delete;

    // Send one Query broadcast. reply_port = our port for receiving the
    // Advertise (goes into the service_port field). false = not open /
    // broadcast not enabled / sendto failed
    [[nodiscard]] static bool send_query(UdpBeaconTransport& transport,
                                         const std::string& broadcast_host,
                                         std::uint16_t directory_port,
                                         std::uint16_t reply_port, MemberId self);

    // Wait for one Advertise on the feed (non-blocking polling for at most
    // wait_ms). On a hit out = the directory endpoint; false = timed out
    // with no reply (or only non-Advertise packets received — keep waiting
    // silently)
    [[nodiscard]] static bool collect_reply(UdpFeed& feed, std::uint32_t wait_ms,
                                            DirectoryEndpoint& out);

    // Blocking combination: send a Query (tries times, waiting wait_ms_per_try
    // each) until an Advertise arrives
    [[nodiscard]] static bool locate(UdpBeaconTransport& transport,
                                     const std::string& broadcast_host,
                                     std::uint16_t directory_port, MemberId self,
                                     std::uint32_t tries,
                                     std::uint32_t wait_ms_per_try,
                                     DirectoryEndpoint& out);
};

} // namespace apollo::net::discovery
