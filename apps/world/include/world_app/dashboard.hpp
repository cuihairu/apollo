#pragma once

// Internal state Dashboard responder (DASH-1, user directive 2026-11-02).
// Embedded in the world/cellServer process, it serves a human-readable status
// page (/) and a scripted JSON query face (/api/state). The stack follows the
// in-repo equivalent (docs/design/dashboard.md §2): no Rust/axum; it keeps the
// apps/admin MetricsHttp pump-driven discipline — accept/read/write all happen
// inside pump(now_ms), host-pump driven, zero internal threads, connection
// occupancy timeout, and rejection above the cap.
//
// Data sources (§4): each module's existing state interface; add a read-only
// query face where one is missing (this batch has the caller inject a snapshot
// callback — the responder holds no business objects, decoupling the data face
// from the transport face).
//
// Security model (§3): binds loopback by default; no token set = no
// authentication; once set, every route (HTML and JSON API) requires
// `Authorization: Bearer <t>` or gets 401. Never pass the token in the query
// string (avoids leakage via browser history/access logs/Referer). Accept only,
// never dial; read-only, with no state-changing endpoint.
//
// Windows: the link TCP base is out of scope for this batch (POSIX only) —
// same terms as MetricsHttp (start returns false, pump is empty, no #if in the
// consumer face).

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "apollo/net/link/tcp_transport.hpp"

namespace world_app {

struct DashboardConfig {
    std::string host = "127.0.0.1";  // loopback-only by default (§3 security model)
    std::uint16_t port = 0;          // 0 = do not assemble (disabled by default)
    std::string token;               // empty = no authentication
    std::uint32_t write_timeout_ms = 5000;  // connection occupancy cap
    std::size_t max_connections = 16;
    // Home page HTML override (empty = built-in world page). Reuse faces
    // (e.g. a gateway-specific page) bring their own complete single page
    // (styles and polling script included); the transport face is unaware of
    // content differences.
    std::string html;
};

// State snapshot callback: returns the JSON text for /api/state (no
// state-changing endpoint of any kind). The caller (host process) owns the
// data-source wiring; this type only provides the HTTP transport face.
using DashboardStateFn = std::function<std::string()>;

#if !defined(_WIN32)

class DashboardResponder {
public:
    DashboardResponder(DashboardConfig config, DashboardStateFn state_fn);

    // Bind and listen (port 0 = kernel-assigned, read back via port() after
    // start — for tests).
    bool start();
    void stop();
    void pump(std::uint64_t now_ms);

    std::uint16_t port() const;
    std::size_t connections() const;
    std::uint64_t served() const;   // connections with completed replies
    std::uint64_t refused() const;  // rejections above the connection cap
    std::uint64_t aborted() const;  // dropped on timeout before headers were complete / before draining
    std::uint64_t unauthorized() const;  // rejections for missing/incorrect token

    // Request-header cap: exceeding it drops the connection (prevents
    // unbounded recv growth).
    static constexpr std::size_t kMaxRequestBytes = 64 * 1024;

private:
    struct Conn {
        std::unique_ptr<apollo::net::link::ILinkTransport> transport;
        std::string recv;      // partial-line receive buffer
        std::string response;  // response copy (outbound box)
        std::size_t sent = 0;
        std::uint64_t deadline_ms = 0;
        bool queued = false;   // request headers complete and response generated
    };

    void accept_new();
    bool read_and_maybe_answer(Conn& conn, std::uint64_t now_ms);
    bool write_out(Conn& conn);
    bool authorized(const std::string& header) const;
    std::string route(const std::string& request, std::uint64_t now_ms) const;

    DashboardConfig config_;
    DashboardStateFn state_fn_;
    apollo::net::link::TcpListener listener_;
    std::vector<Conn> conns_;
    std::atomic<std::uint64_t> served_{0};
    std::atomic<std::uint64_t> refused_{0};
    std::atomic<std::uint64_t> aborted_{0};
    std::atomic<std::uint64_t> unauthorized_{0};
};

#else  // _WIN32

class DashboardResponder {
public:
    DashboardResponder(DashboardConfig, DashboardStateFn) {}

    bool start() { return false; }
    void stop() {}
    void pump(std::uint64_t) {}

    std::uint16_t port() const { return 0; }
    std::size_t connections() const { return 0; }
    std::uint64_t served() const { return 0; }
    std::uint64_t refused() const { return 0; }
    std::uint64_t aborted() const { return 0; }
    std::uint64_t unauthorized() const { return 0; }
};

#endif  // !_WIN32

}  // namespace world_app
