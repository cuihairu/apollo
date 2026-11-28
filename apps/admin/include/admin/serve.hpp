#pragma once

// Options for the AdminApp serve subcommand (the metrics admin channel:
// the two surfaces of the single exporter in logging.md §5.1 -- a passive link
// receives 931 snapshots + HTTP serves /metrics).
// Platform-independent (CLI surface); the assembly lives in admin_serve.cpp
// (the link TCP base is POSIX-only).

#include <cstdint>
#include <string>

namespace apollo::admin {

struct ServeOptions {
    std::string host = "0.0.0.0";    // Metrics link listen host
    std::uint16_t port = 9106;       // Metrics link listen port
    std::string http_host = "0.0.0.0";
    std::uint16_t http_port = 9107;  // Exporter HTTP listen port
    std::string route_json;          // Contract route JSON (empty = build-time
                                     // path)
    std::uint64_t stale_ms = 30000;  // proc_up staleness window
};

int run_serve(const ServeOptions& options);

}  // namespace apollo::admin
