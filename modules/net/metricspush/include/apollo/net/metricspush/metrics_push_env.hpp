#pragma once

// APOLLO_METRICS_PUSH_ADDR environment wiring surface (P3-3 batch: one call
// from app main wires everything up, paired with make_log_push_from_env).
//
// Semantics (logging.md §5.1; metrics never constitute a runtime dependency):
// variable unset/empty = push off; bad value or assembly failure = nullptr
// (metrics uplink degrades, the process itself is unaffected). A non-null
// return = the app holds the handle (alive for the process lifetime).
// Default provider = process-level MetricRegistry snapshot rendering
// (proc = self_name, labels embedded at the source).
//
// Windows: the link TCP base is not part of this batch (POSIX only) — always
// nullptr, no #if at call sites.

#include <cstdlib>
#include <memory>
#include <string>
#include <utility>

#include "apollo/core/metrics/metric_registry.h"
#include "apollo/net/metricspush/metrics_push_client.hpp"

#ifndef APOLLO_METRICS_PUSH_ROUTE_JSON
#define APOLLO_METRICS_PUSH_ROUTE_JSON ""
#endif

namespace apollo::net::metricspush {

// "host:port" parsing (host = IPv4 literal or hostname; IPv6 literals are out
// of scope for the dev surface). Same shape as log_push_env.hpp but defined
// independently (no dependency edge between the two modules; duplication is tolerated).
inline bool parse_host_port(const char* addr, std::string& host,
                            std::uint16_t& port) {
    const std::string s(addr);
    const auto colon = s.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 == s.size()) {
        return false;
    }
    const std::string port_part = s.substr(colon + 1);
    if (port_part.size() > 5) {
        return false;
    }
    unsigned long value = 0;
    for (const char c : port_part) {
        if (c < '0' || c > '9') {
            return false;
        }
        value = value * 10 + static_cast<unsigned long>(c - '0');
    }
    if (value == 0 || value > 65535) {
        return false;
    }
    host = s.substr(0, colon);
    port = static_cast<std::uint16_t>(value);
    return true;
}

// Environment assembly: a non-empty APOLLO_METRICS_PUSH_ADDR (host:port)
// starts a MetricsPushClient (route table = build-time contract path).
// Unset/bad value/assembly failure = nullptr (off / degraded).
inline std::shared_ptr<MetricsPushClient> make_metrics_push_from_env(
    std::string self_name) {
#if defined(_WIN32)
    (void)self_name;
    return nullptr;
#else
    const char* addr = std::getenv("APOLLO_METRICS_PUSH_ADDR");
    if (addr == nullptr || *addr == '\0') {
        return nullptr;
    }
    std::string host;
    std::uint16_t port = 0;
    if (!parse_host_port(addr, host, port)) {
        return nullptr;
    }
    MetricsPushClientConfig config;
    config.host = std::move(host);
    config.port = port;
    config.route_json = APOLLO_METRICS_PUSH_ROUTE_JSON;
    config.self_name = self_name;  // Copy: the provider closure also needs proc
    auto client = std::make_shared<MetricsPushClient>(
        std::move(config),
        [proc = std::move(self_name)] {
            return render_exposition(
                apollo::core::metrics::MetricRegistry::instance().snapshot(),
                proc);
        });
    if (!client->start()) {
        return nullptr;  // Missing/bad route table = degraded, no push face
    }
    return client;
#endif
}

} // namespace apollo::net::metricspush
