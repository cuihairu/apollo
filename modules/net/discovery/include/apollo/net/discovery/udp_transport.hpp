#pragma once

// UDP transport component (G-1 batch C -- library-layer extension).
//
// Batch boundary (narrowing batch B's "UDP belongs to the process-shell batch"
// ruling): the transport **library component** lands in this layer first
// (batch C); the Machined process-shell batch only wires up the daemon main
// loop. This file provides only a minimal socket surface -- no event loop, no
// threads; the main loop belongs to the daemon process shell (same source as
// discovery.hpp's single-threaded drive discipline).
//
//   - UdpBeaconTransport: the UDP implementation of the process-side
//     BeaconTransport -- connectionless sendto, each datagram carries its own
//     destination endpoint (discovery.hpp's directory endpoint model);
//   - UdpFeed: the directory-side receive port -- binds to an endpoint
//     (SO_REUSEADDR supports daemon restarts), non-blocking try_receive for the
//     daemon main loop to poll, feeds Registry::on_packet on a full read.
//
// Contract: endpoints are dotted IPv4 literals (no hostname resolution in the
// skeleton phase -- resolution belongs to the deployment-config layer);
// datagrams longer than or shorter than 32B are silently dropped (wire
// discipline: fixed-size single datagrams; any other length is not this protocol).

#include "discovery.hpp"

#include <cstdint>
#include <string>

namespace apollo::net::discovery {

// Per-datagram size limit for variable-length datagrams (common guard for
// send_bytes / variable-length try_receive; the directory-mirror surface's
// largest snapshot part is far below this)
inline constexpr std::size_t kMaxDatagramSize = 16384;

// Beacon-side UDP transport (sendto semantics: no bind needed; the kernel assigns an ephemeral source port)
class UdpBeaconTransport final : public BeaconTransport {
public:
    UdpBeaconTransport() = default;
    ~UdpBeaconTransport() override;

    UdpBeaconTransport(const UdpBeaconTransport&) = delete;
    UdpBeaconTransport& operator=(const UdpBeaconTransport&) = delete;

    // Open the send socket; repeated calls are idempotent (true if already open). false = socket creation failed
    [[nodiscard]] bool open();
    void close() noexcept;

    [[nodiscard]] bool is_open() const noexcept {
        return handle_ != kInvalidHandle;
    }

    // BeaconTransport: send one wire packet; false = not open / invalid address / sendto failed
    [[nodiscard]] bool send_to(const std::string& host, std::uint16_t port,
                               const std::uint8_t (&buf)[kWireSize]) override;

    // Variable-length datagram send (G-1 closing-batch increment (2): directory-mirror
    // datagram -- same sendto semantics, size limit kMaxDatagramSize). false =
    // not open / invalid address / over limit / failed
    [[nodiscard]] bool send_bytes(const std::string& host, std::uint16_t port,
                                  const std::uint8_t* data, std::size_t len);

    // Enable SO_BROADCAST (broadcast discovery layer: Query is sent to a
    // directed broadcast address such as 127.255.255.255 / a subnet broadcast).
    // Idempotent; false = not open / setsockopt failed
    [[nodiscard]] bool enable_broadcast();

private:
    static constexpr std::intptr_t kInvalidHandle = -1;
    std::intptr_t handle_ = kInvalidHandle;  // POSIX fd / Windows SOCKET (cast in the cpp)
};

// Registry-side receive port (bind + non-blocking polling)
class UdpFeed final {
public:
    UdpFeed() = default;
    ~UdpFeed();

    UdpFeed(const UdpFeed&) = delete;
    UdpFeed& operator=(const UdpFeed&) = delete;

    // Bind to bind_host:bind_port (bind_port=0 = kernel-assigned ephemeral port,
    // for tests); SO_REUSEADDR enabled (same port across daemon restarts).
    // false = bind failed
    [[nodiscard]] bool open(std::uint16_t bind_port,
                            const std::string& bind_host = "0.0.0.0");
    void close() noexcept;

    [[nodiscard]] bool is_open() const noexcept {
        return handle_ != kInvalidHandle;
    }

    // Actually bound port (nonzero after open(0); always 0 when not open)
    [[nodiscard]] std::uint16_t port() const noexcept {
        return bound_port_;
    }

    // Non-blocking receive of one datagram: false = no data yet (EWOULDBLOCK)
    // or length != 32B (foreign-protocol datagram, silently dropped -- callers
    // must not distinguish; just retry on the next poll)
    [[nodiscard]] bool try_receive(std::uint8_t (&buf)[kWireSize]);

    // Same as above, also captures the sender endpoint (for discovery-layer
    // reply routing: Advertise goes back to Query.service_port@sender_host)
    [[nodiscard]] bool try_receive(std::uint8_t (&buf)[kWireSize],
                                   std::string& sender_host,
                                   std::uint16_t& sender_port);

    // Variable-length datagram receive (G-1 closing-batch increment (2):
    // directory-mirror datagram). cap = caller buffer capacity (must be >
    // this protocol's maximum datagram -- a datagram exactly cap bytes is
    // dropped as suspected truncation; silent oversize drops don't pollute
    // later receives). On a hit, len_out = actual length.
    [[nodiscard]] bool try_receive(std::uint8_t* buf, std::size_t cap,
                                   std::size_t& len_out);

    // Same as above, also captures the sender endpoint
    [[nodiscard]] bool try_receive(std::uint8_t* buf, std::size_t cap,
                                   std::size_t& len_out,
                                   std::string& sender_host,
                                   std::uint16_t& sender_port);

private:
    static constexpr std::intptr_t kInvalidHandle = -1;
    std::intptr_t handle_ = kInvalidHandle;
    std::uint16_t bound_port_ = 0;
};

} // namespace apollo::net::discovery
