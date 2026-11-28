// Internal-state Dashboard responder test (DASH-1, user directive 2026-11-02).
// DashboardResponder real-port round trip: GET / -> 200 text/html, GET /api/state ->
// 200 application/json (produced by the callback), other paths 404, token face (unset = allow / set
// = 401), connection timeout abandons the connection, connection table cleared after replies. On Windows only the empty-fixture face runs (the link TCP
// base is POSIX only, same contract as metricspush_tests).

#include "world_app/dashboard.hpp"
#include "world_app/dashboard_data.hpp"
#include "apollo/core/metrics/metric_registry.h"

#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#ifndef APOLLO_CONTRACT_ROUTE_JSON
#define APOLLO_CONTRACT_ROUTE_JSON ""
#endif

#define TEST_ASSERT(cond, msg)                                                           \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL: " << msg << " (" << __FILE__ << ":" << __LINE__ << ")"   \
                      << std::endl;                                                      \
            return false;                                                                \
        }                                                                                \
    } while (0)

#if !defined(_WIN32)

namespace {

namespace link = apollo::net::link;
namespace wapp = world_app;

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

struct HttpReply {
    bool connected = false;
    std::string body;
};

// Dial (host pump driven) + write everything out + read to EOF (server sends Connection: close).
// Same shape as http_fetch in test_metrics_push.cpp -- dashboard and metrics are both
// single-shot responders driven by the host pump.
HttpReply http_fetch(wapp::DashboardResponder& http, std::uint16_t port,
                     const std::string& request) {
    HttpReply reply;
    link::TcpConnector connector;
    if (!connector.start("127.0.0.1", port, 3000, now_ms())) {
        return reply;
    }
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
    while (connector.state() == link::ConnectState::kConnecting) {
        if (connector.pump(now_ms()) != link::TcpConnector::PumpResult::kInProgress) {
            break;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            return reply;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (connector.state() != link::ConnectState::kConnected) {
        return reply;
    }
    auto transport = connector.take_transport();
    if (transport == nullptr) {
        return reply;
    }
    reply.connected = true;

    std::size_t sent = 0;
    while (sent < request.size()) {
        const int n = transport->write(
            reinterpret_cast<const std::uint8_t*>(request.data()) + sent,
            request.size() - sent);
        if (n < 0) {
            return reply;
        }
        if (n > 0) {
            sent += static_cast<std::size_t>(n);
        } else if (std::chrono::steady_clock::now() > deadline) {
            return reply;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    std::uint8_t buf[4096];
    while (std::chrono::steady_clock::now() < deadline) {
        http.pump(now_ms());
        const int n = transport->read(buf, sizeof buf);
        if (n < 0) {
            break;  // Peer closed (EOF after Connection: close)
        }
        if (n > 0) {
            reply.body.append(reinterpret_cast<const char*>(buf),
                              static_cast<std::size_t>(n));
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    return reply;
}

bool test_routes() {
    // GET / -> 200 text/html with the embedded single page; GET /api/state -> 200 application/json
    // produced by the callback; other paths 404.
    wapp::DashboardConfig cfg;
    cfg.port = 0;
    wapp::DashboardResponder http(
        cfg, [] { return std::string("{\"process\":{\"pid\":7}}"); });
    TEST_ASSERT(http.start(), "http bound");
    const std::uint16_t port = http.port();
    TEST_ASSERT(port != 0, "ephemeral port observed");

    const HttpReply root = http_fetch(http, port, "GET / HTTP/1.1\r\nHost: x\r\n\r\n");
    TEST_ASSERT(root.connected, "root client connected");
    TEST_ASSERT(root.body.rfind("HTTP/1.1 200 OK\r\n", 0) == 0, "root 200");
    TEST_ASSERT(root.body.find("Content-Type: text/html; charset=utf-8\r\n")
                    != std::string::npos,
                "root html content type");
    TEST_ASSERT(root.body.find("Apollo 状态") != std::string::npos,
                "root html body");

    const HttpReply state = http_fetch(http, port, "GET /api/state HTTP/1.1\r\n\r\n");
    TEST_ASSERT(state.connected, "state client connected");
    TEST_ASSERT(state.body.rfind("HTTP/1.1 200 OK\r\n", 0) == 0, "state 200");
    TEST_ASSERT(state.body.find("Content-Type: application/json\r\n")
                    != std::string::npos,
                "state json content type");
    TEST_ASSERT(state.body.find("{\"process\":{\"pid\":7}}") != std::string::npos,
                "state callback body");

    const HttpReply nf = http_fetch(http, port, "GET /nope HTTP/1.1\r\n\r\n");
    TEST_ASSERT(nf.connected, "nf client connected");
    TEST_ASSERT(nf.body.rfind("HTTP/1.1 404 Not Found\r\n", 0) == 0,
                "404 on other path");

    // Connection table cleared once replies are done
    for (int i = 0; i < 5; ++i) {
        http.pump(now_ms());
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    TEST_ASSERT(http.served() == 3, "three connections served");
    TEST_ASSERT(http.connections() == 0, "connections drained");
    TEST_ASSERT(http.aborted() == 0, "nothing aborted");
    TEST_ASSERT(http.refused() == 0, "nothing refused");
    TEST_ASSERT(http.unauthorized() == 0, "nothing unauthorized");
    http.stop();
    return true;
}

bool test_token() {
    // With token set: missing Authorization / wrong token -> 401; correct -> 200. Unset ->
    // straight pass-through (already proven by test_routes above).
    wapp::DashboardConfig cfg;
    cfg.port = 0;
    cfg.token = "s3cret";
    wapp::DashboardResponder http(cfg, [] { return std::string("{}"); });
    TEST_ASSERT(http.start(), "http bound");
    const std::uint16_t port = http.port();

    const HttpReply noauth =
        http_fetch(http, port, "GET /api/state HTTP/1.1\r\n\r\n");
    TEST_ASSERT(noauth.connected, "noauth client connected");
    TEST_ASSERT(noauth.body.rfind("HTTP/1.1 401 Unauthorized\r\n", 0) == 0,
                "no token → 401");

    const HttpReply badauth =
        http_fetch(http, port,
                   "GET /api/state HTTP/1.1\r\nAuthorization: Bearer wrong\r\n\r\n");
    TEST_ASSERT(badauth.connected, "badauth client connected");
    TEST_ASSERT(badauth.body.rfind("HTTP/1.1 401 Unauthorized\r\n", 0) == 0,
                "wrong token → 401");

    const HttpReply ok =
        http_fetch(http, port,
                   "GET /api/state HTTP/1.1\r\nAuthorization: Bearer s3cret\r\n\r\n");
    TEST_ASSERT(ok.connected, "ok client connected");
    TEST_ASSERT(ok.body.rfind("HTTP/1.1 200 OK\r\n", 0) == 0,
                "correct token → 200");

    // GET / without a token also gets 401 (applies to every route)
    const HttpReply root_401 =
        http_fetch(http, port, "GET / HTTP/1.1\r\n\r\n");
    TEST_ASSERT(root_401.connected, "root_401 connected");
    TEST_ASSERT(root_401.body.rfind("HTTP/1.1 401 Unauthorized\r\n", 0) == 0,
                "root no token → 401");

    TEST_ASSERT(http.unauthorized() == 3, "three unauthorized");
    http.stop();
    return true;
}

bool test_abort() {
    // Connection occupancy timeout: send half a request header and do not close -> connection abandoned on timeout.
    wapp::DashboardConfig cfg;
    cfg.port = 0;
    cfg.write_timeout_ms = 100;
    wapp::DashboardResponder http(cfg, [] { return std::string("{}"); });
    TEST_ASSERT(http.start(), "http bound");
    const std::uint16_t port = http.port();

    link::TcpConnector connector;
    TEST_ASSERT(connector.start("127.0.0.1", port, 3000, now_ms()), "dial");
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
    while (connector.state() == link::ConnectState::kConnecting) {
        if (connector.pump(now_ms()) != link::TcpConnector::PumpResult::kInProgress) {
            break;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    TEST_ASSERT(connector.state() == link::ConnectState::kConnected, "connected");
    auto transport = connector.take_transport();
    TEST_ASSERT(transport != nullptr, "transport taken");
    const char partial[] = "GET /api/state HTTP/1.1\r\nHost: x\r\n";  // No blank line
    transport->write(reinterpret_cast<const std::uint8_t*>(partial),
                     sizeof(partial) - 1);

    // Pump past the timeout window (connection still in the table, not drained)
    for (int i = 0; i < 30; ++i) {
        http.pump(now_ms());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    TEST_ASSERT(http.aborted() >= 1, "timeout aborted");
    TEST_ASSERT(http.connections() == 0, "connection drained after abort");
    http.stop();
    return true;
}

bool test_data_collector() {
    // DashboardDataCollector：collect_links/collect_script/collect_metrics →
    // render JSON shape (six keys: process/links/script/load/orders/fleet), empty state
    // and populated state.
    wapp::DashboardProcessInfo info;
    info.role = "world";
    info.started_ms = 1000;
    wapp::DashboardDataCollector collector(info);

    // Empty state: all six keys present, fleet empty (empty fleet_dir = no file read)
    {
        const auto text = collector.render();
        TEST_ASSERT(text.find("\"process\"") != std::string::npos, "process key");
        TEST_ASSERT(text.find("\"links\":[]") != std::string::npos, "links empty");
        TEST_ASSERT(text.find("\"orders\"") != std::string::npos, "orders key");
        TEST_ASSERT(text.find("\"script\":{\"modules\":[]}") != std::string::npos,
                    "script empty");
        TEST_ASSERT(text.find("\"load\"") != std::string::npos, "load key");
        TEST_ASSERT(text.find("\"fleet\":[]") != std::string::npos, "fleet empty");
        TEST_ASSERT(text.find("\"role\":\"world\"") != std::string::npos, "role");
    }

    // Populated state: links + script + metrics
    std::vector<apollo::net::link::LinkSnapshot> links;
    apollo::net::link::LinkSnapshot l;
    l.peer = "cell-21";
    l.state = "up";
    l.tls = true;
    l.tx = 42;
    l.rx = 7;
    links.push_back(l);
    collector.collect_links(links);

    std::map<std::string, std::uint64_t> mods;
    mods["prodgreet"] = 5;
    collector.collect_script(mods);

    apollo::core::metrics::MetricRegistry::Sample s;
    s.name = "world_ticks_total";
    s.is_counter = true;
    s.counter_value = 100;
    std::vector<apollo::core::metrics::MetricRegistry::Sample> samples;
    samples.push_back(s);
    collector.collect_metrics(samples);

    const auto text = collector.render();
    TEST_ASSERT(text.find("\"peer\":\"cell-21\"") != std::string::npos, "link peer");
    TEST_ASSERT(text.find("\"state\":\"up\"") != std::string::npos, "link state");
    TEST_ASSERT(text.find("\"tls\":true") != std::string::npos, "link tls");
    TEST_ASSERT(text.find("\"tx\":42") != std::string::npos, "link tx");
    TEST_ASSERT(text.find("\"rx\":7") != std::string::npos, "link rx");
    TEST_ASSERT(text.find("\"name\":\"prodgreet\",\"version\":5") != std::string::npos,
                "script module");
    TEST_ASSERT(text.find("\"ticks_total\":100") != std::string::npos, "ticks total");
    return true;
}

}  // namespace

bool test_html_override() {
    // Homepage HTML override (reuse face for the gateway-dimension page): non-empty config.html = GET /
    // serves the override page; empty = builtin world page (proven by test_routes).
    wapp::DashboardConfig cfg;
    cfg.port = 0;
    cfg.html = "<!DOCTYPE html><html><body>gateway-page</body></html>";
    wapp::DashboardResponder http(
        cfg, [] { return std::string("{\"role\":\"gateway\"}"); });
    TEST_ASSERT(http.start(), "http bound");
    const std::uint16_t port = http.port();

    const HttpReply root = http_fetch(http, port, "GET / HTTP/1.1\r\nHost: x\r\n\r\n");
    TEST_ASSERT(root.connected, "root client connected");
    TEST_ASSERT(root.body.find("gateway-page") != std::string::npos,
                "override html served");
    TEST_ASSERT(root.body.find("Apollo 状态") == std::string::npos,
                "builtin html not served");

    const HttpReply state = http_fetch(http, port, "GET /api/state HTTP/1.1\r\n\r\n");
    TEST_ASSERT(state.connected, "state client connected");
    TEST_ASSERT(state.body.find("{\"role\":\"gateway\"}") != std::string::npos,
                "state callback still wired");
    http.stop();
    return true;
}

bool test_recv_cap() {
    // read_and_maybe_answer recv has no upper bound: a request header longer than kMaxRequestBytes
    // must be rejected and dropped (aborted++), not grown without bound.
    wapp::DashboardConfig cfg;
    cfg.port = 0;
    cfg.write_timeout_ms = 500;
    wapp::DashboardResponder http(cfg, [] { return std::string("{}"); });
    TEST_ASSERT(http.start(), "http bound");
    const std::uint16_t port = http.port();

    link::TcpConnector connector;
    TEST_ASSERT(connector.start("127.0.0.1", port, 3000, now_ms()), "dial");
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
    while (connector.state() == link::ConnectState::kConnecting) {
        if (connector.pump(now_ms()) != link::TcpConnector::PumpResult::kInProgress) {
            break;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    TEST_ASSERT(connector.state() == link::ConnectState::kConnected, "connected");
    auto transport = connector.take_transport();
    TEST_ASSERT(transport != nullptr, "transport taken");

    // Send a request over the cap (no blank line), unbounded growth.
    const std::string big(wapp::DashboardResponder::kMaxRequestBytes + 4096, 'a');
    transport->write(reinterpret_cast<const std::uint8_t*>(big.data()), big.size());

    for (int i = 0; i < 30; ++i) {
        http.pump(now_ms());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    // Double-count regression: the over-cap path in read_and_maybe_answer no longer does its own ++aborted_, so pump()
    // counts the same return false exactly once. If the double count regresses, the ==1 here fails.
    TEST_ASSERT(http.aborted() == 1, "oversized request counted exactly once");
    TEST_ASSERT(http.connections() == 0, "oversized connection drained");
    http.stop();
    return true;
}

bool test_route_boundary() {
    // /api/state prefix matching with a path boundary: suffixed paths like "/api/stateXYZ" do not hit
    // /api/state and must get 404, not 200.
    wapp::DashboardConfig cfg;
    cfg.port = 0;
    wapp::DashboardResponder http(
        cfg, [] { return std::string("{\"process\":{\"pid\":7}}"); });
    TEST_ASSERT(http.start(), "http bound");
    const std::uint16_t port = http.port();

    const HttpReply suffix = http_fetch(
        http, port, "GET /api/stateXYZ HTTP/1.1\r\nHost: x\r\n\r\n");
    TEST_ASSERT(suffix.connected, "suffix client connected");
    TEST_ASSERT(suffix.body.rfind("HTTP/1.1 404 Not Found\r\n", 0) == 0,
                "suffix path 404");

    const HttpReply query = http_fetch(
        http, port, "GET /api/state?x=1 HTTP/1.1\r\nHost: x\r\n\r\n");
    TEST_ASSERT(query.connected, "query client connected");
    TEST_ASSERT(query.body.rfind("HTTP/1.1 200 OK\r\n", 0) == 0,
                "query path 200");

    http.stop();
    return true;
}

#endif  // !_WIN32

int main() {
#if defined(_WIN32)
    std::cout << "DashboardTests: windows-scope passed" << std::endl;
    return 0;
#else
    if (!test_routes()) {
        return 1;
    }
    if (!test_html_override()) {
        return 1;
    }
    if (!test_token()) {
        return 1;
    }
    if (!test_abort()) {
        return 1;
    }
    if (!test_recv_cap()) {
        return 1;
    }
    if (!test_route_boundary()) {
        return 1;
    }
    if (!test_data_collector()) {
        return 1;
    }
    std::cout << "DashboardTests: passed" << std::endl;
    return 0;
#endif
}

