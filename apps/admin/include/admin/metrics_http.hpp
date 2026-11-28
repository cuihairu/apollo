#pragma once

// Metrics HTTP egress seam (apps/admin exporter: the single exporter of
// logging.md §5.1 serving /metrics). A minimal responder -- answers only
// GET /metrics with 200 text/plain, everything else 404; no Host/version
// validation (a local dev surface, not an external service).
//
// Mechanism discipline (seam = self-contained component, host-pump driven,
// zero internal threads): accept/read/write all happen inside pump(now_ms),
// called once per tick by the host's serve loop.
//   Read-side shape (the TcpTransport::read contract): >0 appends to the
//     half-line buffer; 0 = no data this tick (EAGAIN, not a disconnect);
//     <0 = peer closed/errored, drop the connection.
//   Write-side outbound box (a non-blocking write may short-write or return 0;
//     retrying is the caller's job): keep a copy of the response per
//     connection and advance the remainder each tick -- never depend on the
//     peer consuming it all in one go.
//   Connection occupancy timeout (default 5s, including unread requests):
//     drop if not drained / request incomplete, so a slow consumer cannot pin
//     a connection slot; over the cap (default 16) counts as refused.
//
// Disconnect degradation: a dropped scrape = the data is already aggregated in
// the hub (last-wins) and the next pull recovers; admin itself takes no part
// in the business path (the three prohibitions of logging.md §5).
//
// Windows: the link TCP base is out of scope for this batch (POSIX only) --
// start is a no-op and pump is empty; callers need no #if (serve degrades to
// unavailable on Windows, same contract as logger serve).

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "admin/metrics_hub.hpp"
#include "apollo/net/link/tcp_transport.hpp"

namespace apollo::admin {

struct MetricsHttpConfig {
    std::string host = "0.0.0.0";
    std::uint16_t port = 9107;
    std::uint32_t write_timeout_ms = 5000;  // Occupancy cap (drop if incomplete
                                            // or not drained)
    std::size_t max_connections = 16;       // Refuse over the cap (exporter is
                                            // not a concurrency surface)
};

#if !defined(_WIN32)

class MetricsHttp {
public:
    MetricsHttp(MetricsHttpConfig config, MetricsHub& hub);

    // Bind and listen (port 0 = kernel-assigned; read back via port() after
    // start -- for tests)
    bool start();
    void stop();
    void pump(std::uint64_t now_ms);

    std::uint16_t port() const;
    std::size_t connections() const;
    std::uint64_t served() const;   // Connections with a completed response
    std::uint64_t refused() const;  // Refused over the connection cap
    std::uint64_t aborted() const;  // Dropped for timeout / incomplete request
                                    // / undrained response

private:
    struct Conn {
        std::unique_ptr<apollo::net::link::ILinkTransport> transport;
        std::string recv;      // Half-line receive buffer
        std::string response;  // Response copy (the outbound box)
        std::size_t sent = 0;
        std::uint64_t deadline_ms = 0;
        bool queued = false;   // Request headers complete, response generated
    };

    void accept_new();
    bool read_and_maybe_answer(Conn& conn, std::uint64_t now_ms);
    bool write_out(Conn& conn);

    MetricsHttpConfig config_;
    MetricsHub& hub_;
    apollo::net::link::TcpListener listener_;
    std::vector<Conn> conns_;
    std::atomic<std::uint64_t> served_{0};
    std::atomic<std::uint64_t> refused_{0};
    std::atomic<std::uint64_t> aborted_{0};
};

#else  // _WIN32

class MetricsHttp {
public:
    MetricsHttp(MetricsHttpConfig, MetricsHub&) {}  // Empty stub: a
                                                    // non-special member
                                                    // cannot be = default
                                                    // (MSVC C2610)

    bool start() { return false; }
    void stop() {}
    void pump(std::uint64_t) {}

    std::uint16_t port() const { return 0; }
    std::size_t connections() const { return 0; }
    std::uint64_t served() const { return 0; }
    std::uint64_t refused() const { return 0; }
    std::uint64_t aborted() const { return 0; }
};

#endif  // !_WIN32

}  // namespace apollo::admin
