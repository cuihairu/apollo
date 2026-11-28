// HTTP regression suite (audit P1#7 fix, 2026-11-12).
// Server side: ① the connection thread captured a bare this in detach, so after
//   the server was destroyed the handler could touch a dangling router_;
//   connections_ only ever grew (removeConnection was never called) leaking a
//   shared_ptr per connection — changed to the connection threads holding a
//   shared_ptr of router/registry, accessing shared state through it and
//   removing all connections on exit; stop() pulls the lines: set the shutdown
//   flag → the select loop exits → join all connection threads (the original
//   blocking recv could not be pulled).
// Client side: ② receiveResponse had no timeout and no size cap (the peer could
//   block forever / drive OOM) — added a select timeout plus a response size
//   cap; ③ std::stoull/stoi threw on a garbage Content-Length — wrapped in try,
//   treated as a bodyless response; ④ httpGet/httpPost ignored the url and
//   always connected to localhost:80 — parse host/port/path from the url
//   (https rejected).
// Tests connect over a loopback TCP socket: GET/POST roundtrip, entry removal
// after the connection closes, rapid stop() line-pull, a silent peer timing
// out, garbage Content-Length not throwing, oversized responses capped,
// server garbage Content-Length not crashing, httpGet url parsing taking effect;
// audit C2: giant / over-cap Content-Length and a streaming bodyless feed →
// 413 rejection (the original protocol confusion + OOM surface).
#include "apollo/net/http.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

using apollo::net::http::HttpClient;
using apollo::net::http::HttpServer;
using apollo::net::http::Router;
using apollo::net::http::StatusCode;
using apollo::net::http::createHttpClient;
using apollo::net::http::createHttpServer;
using apollo::net::http::httpGet;

#define TEST_ASSERT(cond, msg) \
    do { if (!(cond)) { std::cerr << "FAIL: " << msg << " (" << __FILE__ << ":" << __LINE__ << ")" << std::endl; return false; } } while (0)

// Loopback TCP client connection (POSIX). Each case uses its own port (adjacent
// numbers) to dodge the prior case's connection lingering in TIME_WAIT and
// causing a bind/accept race; ctest runs serially with no conflict
constexpr uint16_t kPortBase = 19241;

#ifndef _WIN32

int connectTcp(uint16_t port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0  // macOS/BSD lack this flag (the process already ignores SIGPIPE, backstop)
#endif

void sendAll(int fd, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) return;  // peer closed / error, stop
        sent += static_cast<size_t>(n);
    }
}

bool waitFor(const std::function<bool()>& pred, int timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

// Spin up a raw TCP silent server: after accept it sends no data at all
// (simulating a peer that never responds) — used by the client response timeout
// case. The listening socket is held by a background thread
void startSilentServer(uint16_t port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    ::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    ::listen(fd, 8);
    std::thread([fd]() {
        struct sockaddr_in peer {};
        socklen_t peerLen = sizeof(peer);
        int c = ::accept(fd, reinterpret_cast<struct sockaddr*>(&peer), &peerLen);
        // hold the connection open, sending nothing
        std::this_thread::sleep_for(std::chrono::seconds(3));
        if (c >= 0) ::close(c);
        ::close(fd);
    }).detach();
}

// ①a GET/POST roundtrip: the request is handled by the server-side handler and a reply is sent back
bool test_roundtrip() {
    auto server = createHttpServer();
    auto router = std::make_shared<Router>();
    router->get("/hello", [](const apollo::net::http::Request&) {
        return apollo::net::http::Response::ok("hello world");
    });
    server->setRouter(router);
    TEST_ASSERT(server->start("127.0.0.1", kPortBase + 0), "server start");

    auto client = createHttpClient();
    TEST_ASSERT(client->connect("127.0.0.1", kPortBase + 0, 2000), "client connect");
    auto resp = client->get("/hello");
    TEST_ASSERT(resp.status == StatusCode::OK, "status OK");
    TEST_ASSERT(resp.body == "hello world", "body roundtrip");
    client->disconnect();
    server->stop();
    return true;
}

// ①b entry removal after the connection closes: client disconnect → the connection thread
// exits via a unified removeConnection and the count returns to zero (the original
// removeConnection was never called, so the count only ever grew)
bool test_connection_removed_after_close() {
    auto server = createHttpServer();
    server->setRouter(std::make_shared<Router>());
    TEST_ASSERT(server->start("127.0.0.1", kPortBase + 1), "server start");

    int fd = connectTcp(kPortBase + 1);
    TEST_ASSERT(fd >= 0, "tcp connect");
    TEST_ASSERT(waitFor([&]() { return server->getConnectionCount() == 1; }, 2000),
                "one connection");

    sendAll(fd, "GET / HTTP/1.1\r\nHost: x\r\n\r\n", sizeof("GET / HTTP/1.1\r\nHost: x\r\n\r\n") - 1);
    char buf[512];
    ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    TEST_ASSERT(n > 0, "got response");

    ::close(fd);
    TEST_ASSERT(waitFor([&]() { return server->getConnectionCount() == 0; }, 2000),
                "connection removed after close");

    server->stop();
    return true;
}

// ①c stop() pulls the lines: while the connection thread is silently parked stop() sets shutdown
// and joins — it must return promptly and the connection table must be cleared (the original
// blocking recv could not be pulled, and after destruction the thread would touch dangling server members)
bool test_stop_collects_threads() {
    auto server = createHttpServer();
    TEST_ASSERT(server->start("127.0.0.1", kPortBase + 2), "server start");

    int fd = connectTcp(kPortBase + 2);
    TEST_ASSERT(fd >= 0, "tcp connect");
    // send no request, the connection thread parks in select
    TEST_ASSERT(waitFor([&]() { return server->getConnectionCount() == 1; }, 2000),
                "one connection");

    const auto t0 = std::chrono::steady_clock::now();
    server->stop();  // pull the lines: should return promptly (≤1s)
    const auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    TEST_ASSERT(dt < 1000, "stop returns promptly");
    TEST_ASSERT(server->getConnectionCount() == 0, "no connections after stop");

    ::close(fd);
    return true;
}

// ②a client response timeout: the peer stays silent → the select timeout returns (the original
// blocking recv hung forever)
bool test_client_response_timeout() {
    startSilentServer(kPortBase + 3);

    auto client = createHttpClient();
    TEST_ASSERT(client->connect("127.0.0.1", kPortBase + 3, 2000), "client connect");
    client->setResponseTimeout(200);

    const auto t0 = std::chrono::steady_clock::now();
    auto resp = client->get("/");  // the peer sends no response
    const auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    (void)resp;
    TEST_ASSERT(dt < 1500, "timeout returns promptly (was infinite block)");

    client->disconnect();
    return true;
}

// ③ client garbage Content-Length does not throw (the original std::stoull threw uncaught)
bool test_client_garbage_content_length_no_throw() {
    auto server = createHttpServer();
    auto router = std::make_shared<Router>();
    router->get("/", [](const apollo::net::http::Request&) {
        apollo::net::http::Response r = apollo::net::http::Response::ok("body");
        r.headers.set("Content-Length", "notanumber");
        return r;
    });
    server->setRouter(router);
    TEST_ASSERT(server->start("127.0.0.1", kPortBase + 4), "server start");

    auto client = createHttpClient();
    TEST_ASSERT(client->connect("127.0.0.1", kPortBase + 4, 2000), "client connect");
    client->setResponseTimeout(1000);

    bool threw = false;
    try {
        auto resp = client->get("/");
        (void)resp;
    } catch (...) {
        threw = true;
    }
    TEST_ASSERT(!threw, "no throw on garbage content-length");

    client->disconnect();
    server->stop();
    return true;
}

// ②b client response size cap: the peer declares a huge Content-Length and keeps
// sending data — the client stops as soon as it hits the cap (without a cap it could
// accumulate without bound and OOM)
bool test_client_oversize_response_capped() {
    auto server = createHttpServer();
    auto router = std::make_shared<Router>();
    router->get("/", [](const apollo::net::http::Request&) {
        std::string big(65536, 'x');  // 64KB body
        return apollo::net::http::Response::ok(big);
    });
    server->setRouter(router);
    TEST_ASSERT(server->start("127.0.0.1", kPortBase + 5), "server start");

    auto client = createHttpClient();
    TEST_ASSERT(client->connect("127.0.0.1", kPortBase + 5, 2000), "client connect");
    client->setMaxResponseSize(4096);  // small cap to speed up the case
    client->setResponseTimeout(3000);

    const auto t0 = std::chrono::steady_clock::now();
    auto resp = client->get("/");
    const auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    // without a cap: it would read all 64KB (body==65536); after the fix it stops at the 4KB cap (body<65536)
    TEST_ASSERT(resp.body.size() < 65536, "response capped below full size");
    TEST_ASSERT(dt < 4000, "capped response returns promptly");

    client->disconnect();
    server->stop();
    return true;
}

// server garbage Content-Length does not crash (the original RequestParser std::stoll threw,
// uncaught in the connection thread → std::terminate)
bool test_server_garbage_content_length_no_crash() {
    auto server = createHttpServer();
    server->setRouter(std::make_shared<Router>());
    TEST_ASSERT(server->start("127.0.0.1", kPortBase + 6), "server start");

    int fd = connectTcp(kPortBase + 6);
    TEST_ASSERT(fd >= 0, "tcp connect");
    sendAll(fd, "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: garbage\r\n\r\n",
            sizeof("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: garbage\r\n\r\n") - 1);

    char buf[512];
    ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    TEST_ASSERT(n > 0, "server responded without crash");

    ::close(fd);
    server->stop();
    return true;
}

// ④ httpGet url parsing takes effect: a non-80 port + path parsed from the url (the original
// ignored the url and always connected to localhost:80)
bool test_httpget_url_parsing() {
    auto server = createHttpServer();
    auto router = std::make_shared<Router>();
    std::atomic<bool> hit{false};
    router->get("/hello", [&](const apollo::net::http::Request&) {
        hit = true;
        return apollo::net::http::Response::ok("pong");
    });
    server->setRouter(router);
    TEST_ASSERT(server->start("127.0.0.1", kPortBase + 7), "server start");

    std::string url = "http://127.0.0.1:" + std::to_string(kPortBase + 7) + "/hello";
    auto resp = httpGet(url, 2000);
    TEST_ASSERT(resp.status == StatusCode::OK, "status OK");
    TEST_ASSERT(hit.load(), "route hit via parsed url");
    TEST_ASSERT(resp.body == "pong", "body from parsed url");

    server->stop();
    return true;
}

// ④ https rejected: the built-in client is TCP-only with no TLS, so it returns serverError (no connection)
bool test_httpget_https_rejected() {
    auto resp = httpGet("https://127.0.0.1:1/x", 200);
    TEST_ASSERT(resp.status == StatusCode::InternalServerError, "https rejected");
    TEST_ASSERT(resp.body == "Invalid URL", "invalid url body");
    return true;
}

// audit m1: URL capability boundary enforcement — the built-in client is IPv4-literal-only
// (resolveHost has no DNS/IPv6 surface). A domain / bracketed IPv6 / bare IPv6 / out-of-range
// port is rejected at the parse layer (body == "Invalid URL", distinct from the "Connection
// failed" of a connect failure) — closing the "resolvable but not connectable" interface gap
// (before the fix a domain would resolve, then fail only at the connect stage).
bool test_httpget_url_boundary_rejected() {
    const char* rejected[] = {
        "http://example.com/x",          // domain (no DNS surface)
        "http://[::1]:8080/x",           // bracketed IPv6
        "http://::1/x",                  // bare IPv6
        "http://127.0.0.1:abc/x",        // non-numeric port
        "http://127.0.0.1:99999/x",      // out-of-range port
        "http://example.com:70000/x",    // domain + out-of-range port
    };
    for (const char* url : rejected) {
        const auto resp = httpGet(url, 200);
        TEST_ASSERT(resp.status == StatusCode::InternalServerError,
                    std::string("boundary rejected: ") + url);
        TEST_ASSERT(resp.body == "Invalid URL",
                    std::string("parse-stage rejection (not connect-stage): ") + url);
    }
    return true;
}

#endif  // !_WIN32

#ifndef _WIN32  // byte-level raw socket regression (the connectTcp/recv surface), skipped on Windows

// audit C2 regression: ① giant Content-Length (u64 wraparound surface) → 413 rejection rather than
// protocol confusion; ② declared body length over cap → 413; ③ no Content-Length streaming feed up to the
// buffer cap → 413 and disconnect
bool test_server_huge_content_length_rejected() {
    auto server = createHttpServer();
    server->setRouter(std::make_shared<Router>());
    TEST_ASSERT(server->start("127.0.0.1", kPortBase + 8), "server start");

    int fd = connectTcp(kPortBase + 8);
    TEST_ASSERT(fd >= 0, "tcp connect");
    const char* req =
        "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 18446744073709551615\r\n\r\n";
    sendAll(fd, req, std::strlen(req));

    char buf[512] = {};
    ssize_t n = ::recv(fd, buf, sizeof(buf) - 1, 0);
    TEST_ASSERT(n > 0, "server responded");
    TEST_ASSERT(std::strstr(buf, "413") != nullptr, "huge length gets 413");

    ::close(fd);
    server->stop();
    return true;
}

bool test_server_body_over_cap_rejected() {
    auto server = createHttpServer();
    server->setRouter(std::make_shared<Router>());
    TEST_ASSERT(server->start("127.0.0.1", kPortBase + 9), "server start");

    int fd = connectTcp(kPortBase + 9);
    TEST_ASSERT(fd >= 0, "tcp connect");
    const std::string req =
        "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: " +
        std::to_string(apollo::net::http::RequestParser::kMaxBodySize + 1) +
        "\r\n\r\n";
    sendAll(fd, req.data(), req.size());

    char buf[512] = {};
    ssize_t n = ::recv(fd, buf, sizeof(buf) - 1, 0);
    TEST_ASSERT(n > 0, "server responded");
    TEST_ASSERT(std::strstr(buf, "413") != nullptr, "over-cap body gets 413");

    ::close(fd);
    server->stop();
    return true;
}

bool test_server_header_flood_capped() {
    auto server = createHttpServer();
    server->setRouter(std::make_shared<Router>());
    TEST_ASSERT(server->start("127.0.0.1", kPortBase + 10), "server start");

    int fd = connectTcp(kPortBase + 10);
    TEST_ASSERT(fd >= 0, "tcp connect");
    // header flood: no \r\n\r\n terminator, no Content-Length, feeding past the buffer cap
    const std::string junk(64 * 1024, 'x');
    const size_t flood = apollo::net::http::RequestParser::kMaxBodySize + 2 * 1024 * 1024;
    for (size_t off = 0; off < flood; off += junk.size()) {
        sendAll(fd, junk.data(), junk.size());  // fails silently when the server disconnects early
    }

    char buf[512] = {};
    ssize_t n = ::recv(fd, buf, sizeof(buf) - 1, 0);
    TEST_ASSERT(n > 0, "server responded or closed");
    TEST_ASSERT(std::strstr(buf, "413") != nullptr, "header flood gets 413");

    ::close(fd);
    server->stop();
    return true;
}

#endif  // !_WIN32

// interface surface: createHttpServer/createHttpClient construct, the setResponseTimeout/
// setMaxResponseSize interfaces agree (compile-time), isRunning is false before start
bool test_interface_compiles() {
    auto server = createHttpServer();
    TEST_ASSERT(!server->isRunning(), "not running before start");
    TEST_ASSERT(server->getConnectionCount() == 0, "no connections before start");

    auto client = createHttpClient();
    client->setResponseTimeout(100);
    client->setMaxResponseSize(1024);
    return true;
}

// audit M2: a user route throwing must not escape the connection thread (escaping means
// std::terminate kills the host process) — render a 500 in place; subsequent requests on a
// keep-alive connection are still served normally (the connection thread surviving proves it:
// before the fix the very first request killed the process, so the case could never reach the later assertions)
bool test_server_route_exception_returns_500() {
    auto server = createHttpServer();
    auto router = std::make_shared<Router>();
    router->get("/ok", [](const apollo::net::http::Request&) {
        return apollo::net::http::Response::ok("fine");
    });
    router->get("/boom", [](const apollo::net::http::Request&)
                   -> apollo::net::http::Response {
        throw std::runtime_error("route blew up");
    });
    router->get("/boom2", [](const apollo::net::http::Request&)
                    -> apollo::net::http::Response {
        throw 42;  // non-std::exception throwable
    });
    server->setRouter(router);
    TEST_ASSERT(server->start("127.0.0.1", kPortBase + 11), "server start");

    auto client = createHttpClient();
    TEST_ASSERT(client->connect("127.0.0.1", kPortBase + 11, 2000), "client connect");
    client->setResponseTimeout(2000);

    const auto boom = client->get("/boom");
    TEST_ASSERT(boom.status == StatusCode::InternalServerError, "throwing route renders 500");
    TEST_ASSERT(boom.body == "Internal Server Error", "500 body rendered");

    const auto boom2 = client->get("/boom2");
    TEST_ASSERT(boom2.status == StatusCode::InternalServerError,
                "non-exception throw renders 500 too");

    const auto ok = client->get("/ok");
    TEST_ASSERT(ok.status == StatusCode::OK, "connection survives route exception");

    client->disconnect();
    server->stop();
    return true;
}

#ifndef _WIN32  // the raw fake server depends on the POSIX socket surface, skipped on Windows

// Raw fake server: after accept it spits out pre-baked bytes, waits a beat, then pulls the
// lines (byte-level control — a real server Router cannot produce the raw bytes of a malformed
// status line / giant Content-Length)
static int startRawResponder(uint16_t port, const std::string& responseBytes) {
    const int listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (listenFd < 0 || ::bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
        ::listen(listenFd, 1) != 0) {
        if (listenFd >= 0) ::close(listenFd);
        return -1;
    }
    std::thread([listenFd, responseBytes]() {
        const int fd = ::accept(listenFd, nullptr, nullptr);
        if (fd >= 0) {
            size_t off = 0;
            while (off < responseBytes.size()) {
#ifdef MSG_NOSIGNAL
                const int flags = MSG_NOSIGNAL;
#else
                const int flags = 0;
#endif
                const ssize_t n =
                    ::send(fd, responseBytes.data() + off, responseBytes.size() - off, flags);
                if (n <= 0) break;
                off += static_cast<size_t>(n);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            ::close(fd);
        }
        ::close(listenFd);
    }).detach();
    return 0;
}

// audit M5①: the peer declares a giant Content-Length (u64 max) and must not pass a 1-byte
// leftover frame as a complete successful packet via the headerBytesReceived+contentLength
// addition wrapping — an over-cap declaration is answered with a protocol error 500 (before
// the fix a 1-byte leftover body + 200 OK was passed through outright).
bool test_client_giant_content_length_rejected() {
    TEST_ASSERT(startRawResponder(kPortBase + 12,
                                  "HTTP/1.1 200 OK\r\n"
                                  "Content-Length: 18446744073709551615\r\n"
                                  "\r\n"
                                  "x") == 0,
                "raw responder up");

    auto client = createHttpClient();
    TEST_ASSERT(client->connect("127.0.0.1", kPortBase + 12, 2000), "client connect");
    client->setMaxResponseSize(4096);
    client->setResponseTimeout(2000);

    const auto resp = client->get("/");
    TEST_ASSERT(resp.status == StatusCode::InternalServerError,
                "giant declared length rejected as protocol error");

    client->disconnect();
    return true;
}

// audit M5②: a garbage status line (stoi throws) and an out-of-range code (99999) must not silently
// hold the default 200 OK (the calling side would treat it as a success packet) — an invalid status
// is raised upward with 500 failure semantics.
bool test_client_invalid_status_rejected() {
    TEST_ASSERT(startRawResponder(kPortBase + 13,
                                  "HTTP/1.1 abc def\r\n"
                                  "Content-Length: 2\r\n"
                                  "\r\n"
                                  "hi") == 0,
                "garbage status responder up");
    TEST_ASSERT(startRawResponder(kPortBase + 14,
                                  "HTTP/1.1 99999 out-of-range\r\n"
                                  "Content-Length: 2\r\n"
                                  "\r\n"
                                  "hi") == 0,
                "out-of-range status responder up");

    auto client = createHttpClient();
    client->setResponseTimeout(2000);

    TEST_ASSERT(client->connect("127.0.0.1", kPortBase + 13, 2000), "client connect");
    const auto garbage = client->get("/");
    TEST_ASSERT(garbage.status == StatusCode::InternalServerError,
                "garbage status line rejected");
    client->disconnect();

    TEST_ASSERT(client->connect("127.0.0.1", kPortBase + 14, 2000), "client reconnect");
    const auto outOfRange = client->get("/");
    TEST_ASSERT(outOfRange.status == StatusCode::InternalServerError,
                "out-of-range status code rejected");
    client->disconnect();

    return true;
}

#endif  // !_WIN32

} // namespace

int main() {
#ifndef _WIN32
    // macOS Release: send after the peer closed → SIGPIPE kills the process by default (linux
    // uses MSG_NOSIGNAL, which macOS lacks) — the process ignores it
    std::signal(SIGPIPE, SIG_IGN);
#endif
    int passed = 0, total = 0;
    auto run = [&](const char* name, bool (*fn)()) {
        std::cout << "== " << name << " ==" << std::endl;
        ++total;
        if (fn()) { ++passed; std::cout << "  PASSED" << std::endl; }
    };
#ifndef _WIN32
    run("test_roundtrip", test_roundtrip);
    run("test_connection_removed_after_close", test_connection_removed_after_close);
    run("test_stop_collects_threads", test_stop_collects_threads);
    run("test_client_response_timeout", test_client_response_timeout);
    run("test_client_garbage_content_length_no_throw", test_client_garbage_content_length_no_throw);
    run("test_client_oversize_response_capped", test_client_oversize_response_capped);
    run("test_server_garbage_content_length_no_crash", test_server_garbage_content_length_no_crash);
    run("test_httpget_url_parsing", test_httpget_url_parsing);
    run("test_httpget_https_rejected", test_httpget_https_rejected);
    run("test_httpget_url_boundary_rejected", test_httpget_url_boundary_rejected);
    run("test_server_huge_content_length_rejected", test_server_huge_content_length_rejected);
    run("test_server_body_over_cap_rejected", test_server_body_over_cap_rejected);
    run("test_server_header_flood_capped", test_server_header_flood_capped);
    run("test_server_route_exception_returns_500", test_server_route_exception_returns_500);
    run("test_client_giant_content_length_rejected", test_client_giant_content_length_rejected);
    run("test_client_invalid_status_rejected", test_client_invalid_status_rejected);
#endif
    run("test_interface_compiles", test_interface_compiles);
    std::cout << "=== Results: " << passed << "/" << total << " passed ===" << std::endl;
    return (passed == total) ? 0 : 1;
}
