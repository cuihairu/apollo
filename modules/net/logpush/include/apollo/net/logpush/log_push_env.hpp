#pragma once

// APOLLO_LOG_PUSH_ADDR environment wiring surface (L4 batch 3: one call from
// app main wires everything up).
//
// Semantics (logging.md §5): variable unset/empty = push off (the v1 single
// outlet is unchanged); bad value or assembly failure = degrade to local-only
// (the local structured file is always the source of truth; collection never
// constitutes a runtime dependency). A non-null return means config.pushSink
// can be bound; the handle is held by the pushSink capture (alive for the
// process lifetime), and the return value is only used for null checks and
// early wiring.
//
// Windows: the link TCP base is not part of this batch (POSIX only) — always
// nullptr, no #if at call sites.

#include <cstdlib>
#include <memory>
#include <string>

#include "apollo/net/logpush/log_push_client.hpp"

#ifndef APOLLO_LOG_PUSH_ROUTE_JSON
#define APOLLO_LOG_PUSH_ROUTE_JSON ""
#endif

namespace apollo::net::logpush {

// "host:port" parsing (host = IPv4 literal or hostname; IPv6 literals are out
// of scope for the dev surface)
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

// Environment assembly: a non-empty APOLLO_LOG_PUSH_ADDR (host:port) starts a
// LogPushClient (route table = build-time contract path). Unset/bad value/
// assembly failure = nullptr (off / degraded).
inline std::shared_ptr<LogPushClient> make_log_push_from_env(
    std::string self_name) {
#if defined(_WIN32)
    (void)self_name;
    return nullptr;
#else
    const char* addr = std::getenv("APOLLO_LOG_PUSH_ADDR");
    if (addr == nullptr || *addr == '\0') {
        return nullptr;
    }
    std::string host;
    std::uint16_t port = 0;
    if (!parse_host_port(addr, host, port)) {
        return nullptr;
    }
    LogPushClientConfig config;
    config.host = std::move(host);
    config.port = port;
    config.route_json = APOLLO_LOG_PUSH_ROUTE_JSON;
    config.self_name = std::move(self_name);
    auto client = std::make_shared<LogPushClient>(std::move(config));
    if (!client->start()) {
        return nullptr;  // Missing/bad route table = degrade to local-only
    }
    return client;
#endif
}

} // namespace apollo::net::logpush
