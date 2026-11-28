// interfaces HTTP/HTTPS ingress real-wiring test (L45 batch 4; real sockets on localhost).
//
// Coverage:
//   1. GET /health → 200 (Content-Length + Connection: close; teardown once the response is fully sent);
//   2. POST /echo → body echoed back byte-identically;
//   3. handler throws → 500 (ingress stays up when a handler crashes);
//   4. ws upgrade round-trip: GET /ws → 101 (with computed Accept) → masked
//      binary echo, ping→pong, close→echo + WsClosed event;
//   5. plain GET on the upgrade route → 400 (no downgrade) + disconnect + zero ws events;
//   6. valid upgrade on an HTTP route → 400 (http routes do not accept upgrades);
//   7. unregistered path → 404;
//   8. garbage byte stream (no header terminator, over the 8 KiB cap) → 431;
//   9. body over the 1 MiB budget → 413 (reject as soon as headers are complete, without waiting for the body);
//  10. HTTPS round-trip: same request semantics over the TLS transport (self-signed fixture);
//  11. parallel listeners = independent instances + disjoint ID ranges (base 0 / 1<<40);
//  12. port conflict → start() throws (bind failures surface, never silent);
//  13. platform callback acceptance chain (L62 batch 15): reject at cap, warning-line hysteresis, per-tick consumption
//      budget, FIFO order, handler exceptions do not break the chain, stale backlog expiry with drop counts;
//  14. callback route real wiring: enqueue 202 / at cap 429, drained handler sees exactly the accepted requests,
//      bodies byte-identical;
//  15. raw frame preservation (signature fidelity): raw_request = request line + headers with original casing +
//      exactly the declared body length (no swallowing of pipelined trailing bytes); body with multibyte UTF-8/NUL preserved byte-identically;
//  16. request timeout budget: not complete within T of the first byte → 408 + disconnect; complete requests are unaffected.
//  17. callback signature gate: HMAC-SHA256 bound to raw_request; positive case enters the chain with 202,
//      missing/bad signature or modified body rejected without acceptance (declared-length mismatch never reaches the handler, see 18).
//  18. signature Reason matrix: each of 8 rejection reasons attributed once (SignatureHeaderMissing
//      covered by 17), including Content-Length overflow protection, case-insensitive scheme prefix,
//      signature header line stripping contract, unconfigured secret.
//
// Windows: the link TCP/TLS transport is not part of the M1 batch (POSIX only) — the test body is a no-op there.

#include "interfaces/callback_chain.hpp"
#include "interfaces/callback_verifier.hpp"
#include "interfaces/http_ingress.hpp"
#include "apollo/utils/crypto.h"
#include "apollo/net/tls/tls_transport.hpp"
#include "apollo/net/ws/frame.hpp"
#include "apollo/net/ws/handshake.hpp"
#include "tls_test_support.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#define TEST_ASSERT(cond, msg) \
    do { \
        if (!(cond)) { \
            std::cerr << "  FAILED: " << msg << " at line " << __LINE__ << std::endl; \
            return false; \
        } \
    } while (0)

namespace {

namespace ws = apollo::net::ws;
using interfaces::CallbackChain;
using interfaces::CallbackChainConfig;
using interfaces::CallbackRequest;
using interfaces::CallbackVerifier;
using interfaces::ClientEndpoint;
using interfaces::ConnectionID;
using interfaces::DisconnectReason;
using interfaces::HttpIngressConfig;
using interfaces::HttpIngressServer;
using interfaces::HttpRequest;
using interfaces::HttpResponse;

enum class EventKind { HttpHandled, WsOpened, WsBinary, WsClosed };

struct RecordedEvent {
    EventKind kind{EventKind::WsClosed};
    ConnectionID connectionId{0};
    ClientEndpoint endpoint;
    DisconnectReason reason{DisconnectReason::TransportError};
    int status{0};
    std::string method;
    std::string path;
    std::vector<std::uint8_t> payload;
};

class RecordingObserver final : public interfaces::IHttpIngressObserver {
public:
    void onHttpHandled(ConnectionID connectionId, const HttpRequest& request,
                       int status) override {
        std::lock_guard<std::mutex> lock(mutex_);
        RecordedEvent event;
        event.kind = EventKind::HttpHandled;
        event.connectionId = connectionId;
        event.status = status;
        event.method = request.method;
        event.path = request.path;
        events_.push_back(std::move(event));
    }

    void onWsOpened(ConnectionID connectionId, const ClientEndpoint& endpoint) override {
        std::lock_guard<std::mutex> lock(mutex_);
        RecordedEvent event;
        event.kind = EventKind::WsOpened;
        event.connectionId = connectionId;
        event.endpoint = endpoint;
        events_.push_back(std::move(event));
    }

    void onWsBinary(ConnectionID connectionId,
                    std::span<const std::uint8_t> payload) override {
        std::lock_guard<std::mutex> lock(mutex_);
        RecordedEvent event;
        event.kind = EventKind::WsBinary;
        event.connectionId = connectionId;
        event.payload.assign(payload.begin(), payload.end());
        events_.push_back(std::move(event));
    }

    void onWsClosed(ConnectionID connectionId, DisconnectReason reason) override {
        std::lock_guard<std::mutex> lock(mutex_);
        RecordedEvent event;
        event.kind = EventKind::WsClosed;
        event.connectionId = connectionId;
        event.reason = reason;
        events_.push_back(std::move(event));
    }

    std::vector<RecordedEvent> snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return events_;
    }

    std::size_t count(EventKind kind) const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::size_t n = 0;
        for (const auto& event : events_) {
            if (event.kind == kind) {
                ++n;
            }
        }
        return n;
    }

private:
    mutable std::mutex mutex_;
    std::vector<RecordedEvent> events_;
};

#if !defined(_WIN32)

// Bare spinning flakes on macOS CI: the retry loop sleeps ≥2ms per tick.
const auto kTick = std::chrono::milliseconds(2);

template <typename Pred>
bool pump_until(HttpIngressServer& ingress, Pred pred, int timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        ingress.pump();
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(kTick);
    }
    ingress.pump();
    return pred();
}

void pump_rounds(HttpIngressServer& ingress, int durationMs) {
    pump_until(ingress, [] { return false; }, durationMs);
}

// Demo route setup (same surface as apps/interfaces main; dedicated upgrade route /ws).
void install_demo_routes(HttpIngressServer& server) {
    server.setHttpRoute("/health", [](const HttpRequest&) {
        HttpResponse response;
        const std::string body = "{\"status\":\"ok\"}\n";
        response.body.assign(body.begin(), body.end());
        return response;
    });
    server.setHttpRoute("/echo", [](const HttpRequest& request) {
        HttpResponse response;
        response.body = request.body;
        return response;
    });
    server.setHttpRoute("/boom", [](const HttpRequest&) -> HttpResponse {
        throw std::runtime_error("handler exploded");
    });
    server.setWsRoute("/ws");
}

std::unique_ptr<HttpIngressServer> make_ingress(
    RecordingObserver& observer, apollo::net::tls::TlsServerContext* tls = nullptr,
    std::uint64_t connection_id_base = 0) {
    HttpIngressConfig config;
    config.host = "127.0.0.1";
    config.port = 0;  // kernel-assigned; listenPort() reads the actual port
    config.tls = tls;
    config.connectionIdBase = connection_id_base;
    auto ingress = interfaces::makeHttpIngressServer(config);
    install_demo_routes(*ingress);
    ingress->setObserver(&observer);
    ingress->start();
    return ingress;
}

// ---- HTTP/ws test client (blocking sockets; standalone implementation, does not reuse the code under test send/recv path) ----

const char* kClientKey = "dGhlIHNhbXBsZSBub25jZQ==";

std::vector<std::uint8_t> upgrade_request(const std::string& method, const std::string& path) {
    const std::string req = std::string(method) + " " + path + " HTTP/1.1\r\n"
                            "Host: localhost\r\n"
                            "Upgrade: websocket\r\n"
                            "Connection: Upgrade\r\n"
                            "Sec-WebSocket-Key: " + std::string(kClientKey) + "\r\n"
                            "Sec-WebSocket-Version: 13\r\n"
                            "\r\n";
    return {req.begin(), req.end()};
}

std::vector<std::uint8_t> plain_request(const std::string& method, const std::string& path,
                                        const std::string& body = "") {
    std::string req = std::string(method) + " " + path + " HTTP/1.1\r\n"
                      "Host: localhost\r\n";
    if (!body.empty()) {
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "\r\n" + body;
    return {req.begin(), req.end()};
}

std::string unsigned_callback_frame(const std::string& body) {
    // No opening for "declared length != actual length": the ingress reads exactly the declared byte count before dispatch,
    // so a complete request with mismatched length cannot be produced in practice (too large hangs until timeout, too small truncates the body).
    return "POST /callbacks HTTP/1.1\r\n"
           "Host: localhost\r\n"
           "Content-Length: " +
           std::to_string(body.size()) + "\r\n\r\n" + body;
}

std::string signed_callback_frame(const std::string& body, const std::string& secret) {
    std::string frame = unsigned_callback_frame(body);
    const std::string mac =
        apollo::utils::HMAC::sha256(secret, frame.data(), frame.size());
    const std::string separator("\r\n\r\n");
    const std::size_t at = frame.rfind(separator);
    if (at == std::string::npos) {
        throw std::runtime_error("callback test frame malformed");
    }
    return frame.substr(0, at + 2) + "X-Signature: hmac-sha256=" + mac +
           frame.substr(at);
}

void install_callback_route(HttpIngressServer& server, CallbackChain& chain,
                            const CallbackVerifier& verifier) {
    server.setHttpRoute("/callbacks", [&chain, &verifier](const HttpRequest& request) {
        HttpResponse response;
        const auto verified = verifier.verify(request);
        if (!verified.valid) {
            response.status = verified.status;
            response.reason = verified.status == 401 ? "Unauthorized" : "Forbidden";
            const std::string body =
                verified.status == 401 ? "callback signature mismatch\n"
                                       : "callback signature malformed\n";
            response.body.assign(body.begin(), body.end());
            return response;
        }
        const auto result = chain.push(interfaces::snapshot(request));
        response.status = result.accepted ? 202 : 429;
        response.reason = result.accepted ? "Accepted" : "Too Many Requests";
        const std::string body =
            result.accepted ? "accepted\n" : "callback backlog full\n";
        response.body.assign(body.begin(), body.end());
        return response;
    });
}

// Unit-level signature matrix fixture: raw_request / body / headers mirror the ingress parser output,
// each negative case changes exactly one facet, so the outcome attributes to that facet.
struct CallbackFixture {
    HttpRequest request;
    std::string digest;  // correct digest that passes the signature gate (computed over the frame without the signature header line)
};

CallbackFixture callback_fixture(const std::string& body, const std::string& secret) {
    const std::string frame_no_sig = "POST /callbacks HTTP/1.1\r\n"
                                     "Host: localhost\r\n"
                                     "Content-Length: " + std::to_string(body.size()) +
                                     "\r\n\r\n" + body;
    const std::string digest = apollo::utils::HMAC::sha256(secret, frame_no_sig.data(),
                                                           frame_no_sig.size());
    const std::string separator("\r\n\r\n");
    const std::size_t at = frame_no_sig.rfind(separator);
    const std::string raw = frame_no_sig.substr(0, at + 2) +
                            "X-Signature: hmac-sha256=" + digest + frame_no_sig.substr(at);

    HttpRequest request;
    request.method = "POST";
    request.path = "/callbacks";
    request.headers.emplace_back("content-length", std::to_string(body.size()));
    request.headers.emplace_back("x-signature", "hmac-sha256=" + digest);
    request.body.assign(body.begin(), body.end());
    request.raw_request.assign(raw.begin(), raw.end());
    return {request, digest};
}

// Explicit byte construction: initializing from a const char* literal truncates at the first NUL into an empty body,
// while the signature case needs a binary body containing NUL (an empty body makes body.back() out of bounds, UB).
std::string binary_callback_body() {
    return std::string{'\x00', static_cast<char>(0xff), '-', 'b', 'i', 'n',
                       'a', 'r', 'y', ' ', 'c', 'a', 'l', 'l', 'b', 'a',
                       'c', 'k'};
}

// Client → server frame (must be masked).
void append_masked_frame(std::vector<std::uint8_t>& out, ws::OpCode opcode,
                         const std::vector<std::uint8_t>& payload, std::uint8_t mask_key) {
    out.push_back(0x80 | static_cast<std::uint8_t>(opcode));
    const std::size_t size = payload.size();
    if (size < 126) {
        out.push_back(0x80 | static_cast<std::uint8_t>(size));
    } else if (size <= 0xFFFF) {
        out.push_back(0x80 | 126);
        out.push_back(static_cast<std::uint8_t>(size >> 8));
        out.push_back(static_cast<std::uint8_t>(size & 0xFF));
    } else {
        out.push_back(0x80 | 127);
        for (int shift = 56; shift >= 0; shift -= 8) {
            out.push_back(static_cast<std::uint8_t>((size >> shift) & 0xFF));
        }
    }
    for (int i = 0; i < 4; ++i) {
        out.push_back(mask_key);
    }
    for (std::size_t i = 0; i < size; ++i) {
        out.push_back(payload[i] ^ mask_key);
    }
}

constexpr char kHeaderTerm[] = "\r\n\r\n";

class HttpTestClient {
public:
    ~HttpTestClient() { close(); }

    bool connect(const std::string& host, std::uint16_t port) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) {
            return false;
        }
        timeval tv{};
        tv.tv_sec = 10;  // per-recv cap: guards against CI hangs
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        ::sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1 ||
            ::connect(fd_, reinterpret_cast<::sockaddr*>(&addr), sizeof addr) != 0) {
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        return true;
    }

    void sendAll(const std::vector<std::uint8_t>& bytes) {
        std::size_t off = 0;
        while (off < bytes.size()) {
            const ssize_t n = ::send(fd_, bytes.data() + off, bytes.size() - off, 0);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                return;
            }
            off += static_cast<std::size_t>(n);
        }
    }

    // Read an HTTP response (headers up to \r\n\r\n plus the body specified by Content-Length).
    bool recvHttpResponse(std::string& response) {
        while (buf_.size() < 16 * 1024) {
            const auto terminator = std::search(buf_.begin(), buf_.end(),
                                                kHeaderTerm, kHeaderTerm + 4);
            if (terminator != buf_.end()) {
                break;
            }
            if (!fill()) {
                return false;
            }
        }
        if (buf_.size() >= 16 * 1024) {
            return false;
        }
        const auto terminator = std::search(buf_.begin(), buf_.end(),
                                            kHeaderTerm, kHeaderTerm + 4);
        const std::string head(buf_.begin(), terminator + 4);
        std::size_t body_len = 0;
        const auto marker = head.find("Content-Length:");
        if (marker != std::string::npos) {
            body_len = static_cast<std::size_t>(
                std::strtoull(head.c_str() + marker + 15, nullptr, 10));
        }
        while (buf_.size() < head.size() + body_len) {
            if (!fill()) {
                return false;
            }
        }
        response = head + std::string(
                             buf_.begin() + static_cast<long>(head.size()),
                             buf_.begin() + static_cast<long>(head.size() + body_len));
        buf_.erase(buf_.begin(),
                   buf_.begin() + static_cast<long>(head.size() + body_len));
        return true;
    }

    // Read one server frame (unmasked).
    bool recvWsFrame(std::uint8_t& opcode, std::vector<std::uint8_t>& payload) {
        for (;;) {
            if (buf_.size() >= 2) {
                const std::uint8_t b0 = buf_[0];
                const std::uint8_t b1 = buf_[1];
                if ((b1 & 0x80) != 0) {
                    return false;  // server frames are unmasked — a set mask bit is invalid
                }
                const std::size_t len7 = b1 & 0x7F;
                if ((len7 == 126 && buf_.size() < 4) ||
                    (len7 == 127 && buf_.size() < 10)) {
                    if (!fill()) {
                        return false;
                    }
                    continue;
                }
                std::size_t header = 2;
                std::size_t len = len7;
                if (len7 == 126) {
                    len = (static_cast<std::size_t>(buf_[2]) << 8) | buf_[3];
                    header = 4;
                } else if (len7 == 127) {
                    len = 0;
                    for (int i = 0; i < 8; ++i) {
                        len = (len << 8) | buf_[2 + i];
                    }
                    header = 10;
                }
                if (buf_.size() >= header + len) {
                    opcode = b0 & 0x0F;
                    payload.assign(buf_.begin() + static_cast<long>(header),
                                   buf_.begin() + static_cast<long>(header + len));
                    buf_.erase(buf_.begin(), buf_.begin() + static_cast<long>(header + len));
                    return true;
                }
            }
            if (!fill()) {
                return false;
            }
        }
    }

    bool waitEof(int timeoutMs) {
        pollfd pfd{fd_, POLLIN, 0};
        if (::poll(&pfd, 1, timeoutMs) <= 0) {
            return false;
        }
        std::uint8_t scratch[64];
        const ssize_t n = ::recv(fd_, scratch, sizeof scratch, 0);
        return n <= 0;
    }

    void close() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

private:
    bool fill() {
        std::uint8_t chunk[4096];
        const ssize_t n = ::recv(fd_, chunk, sizeof chunk, 0);
        if (n <= 0) {
            return false;
        }
        buf_.insert(buf_.end(), chunk, chunk + n);
        return true;
    }

    int fd_ = -1;
    std::vector<std::uint8_t> buf_;
};

// ---- 1. GET /health → 200 ----

bool test_http_get_health() {
    std::cout << "Running: test_http_get_health..." << std::endl;

    RecordingObserver observer;
    auto ingress = make_ingress(observer);
    TEST_ASSERT(ingress->listenPort() != 0, "ephemeral port assigned");

    HttpTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");
    client.sendAll(plain_request("GET", "/health"));

    std::string response;
    TEST_ASSERT(pump_until(*ingress, [&] { return client.recvHttpResponse(response); },
                           2000),
                "response received");
    TEST_ASSERT(response.find("200") != std::string::npos, "200 status");
    TEST_ASSERT(response.find("Connection: close") != std::string::npos,
                "close declared");
    TEST_ASSERT(response.rfind("{\"status\":\"ok\"}\n") == response.size() - 16,
                "health body");
    TEST_ASSERT(client.waitEof(2000), "connection closed after response");

    TEST_ASSERT(pump_until(*ingress,
                           [&] { return observer.count(EventKind::HttpHandled) == 1; },
                           2000),
                "handled event");
    const auto events = observer.snapshot();
    TEST_ASSERT(events[0].status == 200, "status recorded");
    TEST_ASSERT(events[0].path == "/health", "path recorded");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 2. POST /echo → body echo ----

bool test_http_post_echo() {
    std::cout << "Running: test_http_post_echo..." << std::endl;

    RecordingObserver observer;
    auto ingress = make_ingress(observer);

    HttpTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");
    const std::string body = "echo-payload-123";
    client.sendAll(plain_request("POST", "/echo", body));

    std::string response;
    TEST_ASSERT(pump_until(*ingress, [&] { return client.recvHttpResponse(response); },
                           2000),
                "response received");
    TEST_ASSERT(response.find("200") != std::string::npos, "200 status");
    TEST_ASSERT(response.rfind(body) == response.size() - body.size(), "body echoed");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 3. handler throws → 500 ----

bool test_handler_throw_500() {
    std::cout << "Running: test_handler_throw_500..." << std::endl;

    RecordingObserver observer;
    auto ingress = make_ingress(observer);

    HttpTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");
    client.sendAll(plain_request("GET", "/boom"));

    std::string response;
    TEST_ASSERT(pump_until(*ingress, [&] { return client.recvHttpResponse(response); },
                           2000),
                "response received");
    TEST_ASSERT(response.find("500") != std::string::npos, "500 status");
    TEST_ASSERT(response.find("handler error") != std::string::npos, "error body");

    TEST_ASSERT(pump_until(*ingress,
                           [&] { return observer.count(EventKind::HttpHandled) == 1; },
                           2000),
                "handled event");
    TEST_ASSERT(observer.snapshot()[0].status == 500, "500 recorded");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 4. ws upgrade round-trip (echo lifecycle + control-frame acknowledgements) ----

bool test_ws_upgrade_on_ws_route() {
    std::cout << "Running: test_ws_upgrade_on_ws_route..." << std::endl;

    RecordingObserver observer;
    auto ingress = make_ingress(observer);

    HttpTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");
    client.sendAll(upgrade_request("GET", "/ws"));

    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::WsOpened) == 1; },
                           2000),
                "opened after upgrade");
    std::string response;
    TEST_ASSERT(client.recvHttpResponse(response), "101 response received");
    TEST_ASSERT(response.find("101") != std::string::npos, "switching protocols");
    TEST_ASSERT(response.find("Sec-WebSocket-Accept: "
                              + ws::compute_accept_key(kClientKey)) != std::string::npos,
                "accept key computed");
    TEST_ASSERT(observer.snapshot()[0].connectionId == 1, "id from base 0");

    // binary echo: the dedicated route lifecycle does not go through the HTTP handler.
    const std::vector<std::uint8_t> payload{'h', 'e', 'l', 'l', 'o'};
    std::vector<std::uint8_t> frame;
    append_masked_frame(frame, ws::OpCode::kBinary, payload, 0x3c);
    client.sendAll(frame);
    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::WsBinary) == 1; },
                           2000),
                "binary reached observer");
    std::uint8_t opcode = 0;
    std::vector<std::uint8_t> echoed;
    TEST_ASSERT(client.recvWsFrame(opcode, echoed), "echo frame received");
    TEST_ASSERT(opcode == static_cast<std::uint8_t>(ws::OpCode::kBinary),
                "echo is binary");
    TEST_ASSERT(echoed == payload, "echo payload intact");

    // ping → pong acknowledgement (unchanged payload).
    const std::vector<std::uint8_t> ping_data{'a', 'b'};
    std::vector<std::uint8_t> ping_frame;
    append_masked_frame(ping_frame, ws::OpCode::kPing, ping_data, 0x11);
    client.sendAll(ping_frame);
    pump_rounds(*ingress, 100);  // acknowledgements are written inside the pump (no separate send thread in this process)
    TEST_ASSERT(client.recvWsFrame(opcode, echoed), "pong received");
    TEST_ASSERT(opcode == static_cast<std::uint8_t>(ws::OpCode::kPong), "pong opcode");
    TEST_ASSERT(echoed == ping_data, "pong payload intact");

    // close → close echo + WsClosed。
    const std::vector<std::uint8_t> close_data{0x03, 0xE8};  // code 1000
    std::vector<std::uint8_t> close_frame;
    append_masked_frame(close_frame, ws::OpCode::kClose, close_data, 0x22);
    client.sendAll(close_frame);
    pump_rounds(*ingress, 100);
    TEST_ASSERT(client.recvWsFrame(opcode, echoed), "close echo received");
    TEST_ASSERT(opcode == static_cast<std::uint8_t>(ws::OpCode::kClose), "close opcode");
    TEST_ASSERT(echoed == close_data, "close code echoed");
    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::WsClosed) == 1; },
                           2000),
                "closed event");
    TEST_ASSERT(observer.snapshot().back().reason == DisconnectReason::NormalClose,
                "normal close");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 5. plain GET on the upgrade route → 400 (no downgrade) ----

bool test_plain_get_on_ws_route_rejected() {
    std::cout << "Running: test_plain_get_on_ws_route_rejected..." << std::endl;

    RecordingObserver observer;
    auto ingress = make_ingress(observer);

    HttpTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");
    client.sendAll(plain_request("GET", "/ws"));

    pump_rounds(*ingress, 300);
    std::string response;
    TEST_ASSERT(client.recvHttpResponse(response), "reject response received");
    TEST_ASSERT(response.find("400") != std::string::npos, "400 status");
    TEST_ASSERT(response.find("upgrade route requires websocket upgrade") != std::string::npos,
                "reason body");
    TEST_ASSERT(client.waitEof(2000), "connection closed after reject");

    TEST_ASSERT(observer.count(EventKind::WsOpened) == 0, "no ws opened");
    TEST_ASSERT(observer.count(EventKind::WsBinary) == 0, "no ws frames");
    TEST_ASSERT(observer.count(EventKind::HttpHandled) == 1, "http handled recorded");
    TEST_ASSERT(observer.snapshot()[0].status == 400, "400 recorded");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 6. valid upgrade on an HTTP route → 400 ----

bool test_ws_upgrade_on_http_route_rejected() {
    std::cout << "Running: test_ws_upgrade_on_http_route_rejected..." << std::endl;

    RecordingObserver observer;
    auto ingress = make_ingress(observer);

    HttpTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");
    client.sendAll(upgrade_request("GET", "/health"));

    pump_rounds(*ingress, 300);
    std::string response;
    TEST_ASSERT(client.recvHttpResponse(response), "reject response received");
    TEST_ASSERT(response.find("400") != std::string::npos, "400 status");
    TEST_ASSERT(response.find("websocket upgrade not allowed on http route") != std::string::npos,
                "reason body");
    TEST_ASSERT(client.waitEof(2000), "connection closed after reject");
    TEST_ASSERT(observer.count(EventKind::WsOpened) == 0, "no ws lifecycle on http route");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 7. unregistered path → 404 ----

bool test_unknown_path_404() {
    std::cout << "Running: test_unknown_path_404..." << std::endl;

    RecordingObserver observer;
    auto ingress = make_ingress(observer);

    HttpTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");
    client.sendAll(plain_request("GET", "/nope"));

    pump_rounds(*ingress, 300);
    std::string response;
    TEST_ASSERT(client.recvHttpResponse(response), "response received");
    TEST_ASSERT(response.find("404") != std::string::npos, "404 status");
    TEST_ASSERT(response.find("no such route") != std::string::npos, "reason body");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 8. garbage byte stream (over the header cap) → 431 ----

bool test_header_too_large_431() {
    std::cout << "Running: test_header_too_large_431..." << std::endl;

    RecordingObserver observer;
    auto ingress = make_ingress(observer);

    HttpTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");
    std::vector<std::uint8_t> garbage(9 * 1024, 'x');  // over the 8 KiB header budget
    client.sendAll(garbage);

    pump_rounds(*ingress, 300);
    std::string response;
    TEST_ASSERT(client.recvHttpResponse(response), "reject response received");
    TEST_ASSERT(response.find("431") != std::string::npos, "431 status");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 9. body over the 1 MiB budget → 413 (reject on complete headers) ----

bool test_body_too_large_413() {
    std::cout << "Running: test_body_too_large_413..." << std::endl;

    RecordingObserver observer;
    auto ingress = make_ingress(observer);

    HttpTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");
    // Only declare an over-budget body length (do not actually send 1 MiB + 1 byte — rejection should occur as soon as headers complete).
    const std::string req = "POST /echo HTTP/1.1\r\n"
                            "Host: localhost\r\n"
                            "Content-Length: 1048577\r\n"
                            "\r\n";
    client.sendAll({req.begin(), req.end()});

    pump_rounds(*ingress, 300);
    std::string response;
    TEST_ASSERT(client.recvHttpResponse(response), "reject response received");
    TEST_ASSERT(response.find("413") != std::string::npos, "413 status");
    TEST_ASSERT(client.waitEof(2000), "connection closed after reject");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 10. HTTPS round-trip (same semantics over the TLS transport) ----

bool test_https_roundtrip() {
    std::cout << "Running: test_https_roundtrip..." << std::endl;

    const std::string dir = "/tmp/apollo-interfaces-tests-" + std::to_string(::getpid());
    TEST_ASSERT(::system(("mkdir -p " + dir).c_str()) == 0, "cert dir created");
    const auto certs = tls_test_support::generate_self_signed(dir, "https", "localhost");
    TEST_ASSERT(certs.error.empty(), "self-signed cert generated");

    apollo::net::tls::TlsServerContext tls_context;
    const auto loaded = tls_context.load(certs.cert_path, certs.key_path);
    TEST_ASSERT(loaded.ok, "tls context loaded");

    RecordingObserver observer;
    auto ingress = make_ingress(observer, &tls_context);
    TEST_ASSERT(ingress->listenPort() != 0, "ephemeral port assigned");

    tls_test_support::TlsClient client;
    std::string error;
    TEST_ASSERT(client.start("127.0.0.1", ingress->listenPort(), error), "tls client started");

    std::vector<std::uint8_t> stream;
    auto drain_tls = [&](std::vector<std::uint8_t>& sink) {
        std::uint8_t chunk[4096];
        for (;;) {
            const int n = client.read(chunk, sizeof chunk);
            if (n <= 0) {
                break;
            }
            sink.insert(sink.end(), chunk, chunk + n);
        }
    };

    // Step both sides until the TLS handshake completes (server-side SSL_accept advances implicitly inside the ingress pump).
    const auto connected = pump_until(*ingress, [&] {
        return client.step() == tls_test_support::TlsClient::Step::kConnected;
    }, 5000);
    TEST_ASSERT(connected, "tls handshake completed");

    const auto request = plain_request("GET", "/health");
    {
        std::size_t off = 0;
        const auto sent = pump_until(*ingress, [&] {
            while (off < request.size()) {
                const int n = client.write(request.data() + off, request.size() - off);
                if (n <= 0) {
                    break;
                }
                off += static_cast<std::size_t>(n);
            }
            return off == request.size();
        }, 5000);
        TEST_ASSERT(sent, "request sent over tls");
    }

    const auto handled = pump_until(*ingress, [&] {
        drain_tls(stream);
        return observer.count(EventKind::HttpHandled) == 1;
    }, 5000);
    TEST_ASSERT(handled, "handled over https");
    // The response arrives one tick after HttpHandled (same race as the wss 101): keep pumping until the response body is truly visible, then
    // assert — the check is not weakened, only the same-tick race is removed.
    TEST_ASSERT(pump_until(*ingress,
                           [&] {
                               drain_tls(stream);
                               const std::string response(
                                   reinterpret_cast<const char*>(stream.data()),
                                   stream.size());
                               return response.find("200") != std::string::npos
                                      && response.find("{\"status\":\"ok\"}\n")
                                             != std::string::npos;
                           },
                           5000),
                "response captured over tls stream");
    const std::string response(reinterpret_cast<const char*>(stream.data()), stream.size());
    TEST_ASSERT(response.find("200") != std::string::npos, "200 seen in tls stream");
    TEST_ASSERT(response.find("Connection: close") != std::string::npos, "close declared");
    TEST_ASSERT(response.find("{\"status\":\"ok\"}\n") != std::string::npos, "health body");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 11. parallel listeners = independent instances + disjoint ID ranges ----

bool test_parallel_listeners_disjoint_ids() {
    std::cout << "Running: test_parallel_listeners_disjoint_ids..." << std::endl;

    RecordingObserver observer_a;
    RecordingObserver observer_b;
    constexpr std::uint64_t kIdStride = std::uint64_t{1} << 40;
    auto ingress_a = make_ingress(observer_a, nullptr, 0);
    auto ingress_b = make_ingress(observer_b, nullptr, kIdStride);
    TEST_ASSERT(ingress_a->listenPort() != ingress_b->listenPort(),
                "distinct ephemeral ports");

    HttpTestClient client_a;
    TEST_ASSERT(client_a.connect("127.0.0.1", ingress_a->listenPort()), "client a connected");
    client_a.sendAll(plain_request("GET", "/health"));
    HttpTestClient client_b;
    TEST_ASSERT(client_b.connect("127.0.0.1", ingress_b->listenPort()), "client b connected");
    client_b.sendAll(plain_request("GET", "/health"));

    TEST_ASSERT(pump_until(*ingress_a,
                           [&] { return observer_a.count(EventKind::HttpHandled) == 1; },
                           2000),
                "a handled");
    TEST_ASSERT(pump_until(*ingress_b,
                           [&] { return observer_b.count(EventKind::HttpHandled) == 1; },
                           2000),
                "b handled");
    const auto id_a = observer_a.snapshot()[0].connectionId;
    const auto id_b = observer_b.snapshot()[0].connectionId;
    TEST_ASSERT(id_a == 1, "a id from base 0");
    TEST_ASSERT(id_b == kIdStride + 1, "b id from base 1<<40");

    ingress_a->stop();
    ingress_b->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 12. port conflict → start() throws ----

bool test_port_conflict_start_throws() {
    std::cout << "Running: test_port_conflict_start_throws..." << std::endl;

    RecordingObserver observer;
    auto first = make_ingress(observer);
    const auto port = first->listenPort();
    TEST_ASSERT(port != 0, "first listening");

    HttpIngressConfig config;
    config.host = "127.0.0.1";
    config.port = port;
    auto second = interfaces::makeHttpIngressServer(config);
    bool threw = false;
    try {
        second->start();
    } catch (const std::exception&) {
        threw = true;
    }
    TEST_ASSERT(threw, "bind conflict throws");

    // The first instance is unaffected by the conflict and keeps serving normally.
    HttpTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", port), "first still accepting");
    client.sendAll(plain_request("GET", "/health"));
    std::string response;
    TEST_ASSERT(pump_until(*first, [&] { return client.recvHttpResponse(response); }, 2000),
                "first still serving");

    first->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 13. bounded single-writer callback chain (unit: cap/hysteresis/rejection/per-tick budget/exceptions/expiry) ----

bool test_callback_chain_bounded_single_writer() {
    std::cout << "Running: test_callback_chain_bounded_single_writer..." << std::endl;

    CallbackChainConfig config;
    config.cap = 4;
    config.high_watermark = 3;
    config.max_per_pump = 2;
    config.expire_after = std::chrono::milliseconds(50);
    CallbackChain chain(config);

    auto make = [](const std::string& path) {
        HttpRequest request;
        request.method = "POST";
        request.path = path;
        const std::string body = "body-of-" + path;
        request.body.assign(body.begin(), body.end());
        return interfaces::snapshot(request);
    };

    // cap 4 / warning line 3: the third entry crosses the line and warns once, the fourth does not repeat (hysteresis).
    TEST_ASSERT(chain.push(make("/a")).accepted, "first accepted");
    const auto second = chain.push(make("/b"));
    TEST_ASSERT(second.accepted && !second.high_watermark, "below line no alarm");
    const auto third = chain.push(make("/c"));
    TEST_ASSERT(third.accepted && third.high_watermark, "third crosses line, alarm once");
    const auto fourth = chain.push(make("/d"));
    TEST_ASSERT(fourth.accepted && !fourth.high_watermark, "no repeat alarm (hysteresis)");
    TEST_ASSERT(fourth.id == 4, "sequential ids");
    const auto fifth = chain.push(make("/e"));
    TEST_ASSERT(!fifth.accepted && fifth.id == 0, "cap reject assigns no id");
    TEST_ASSERT(chain.rejected_count() == 1, "rejection counted");
    TEST_ASSERT(chain.size() == 4, "four queued");

    // per-tick consumption budget 2: two ticks consume two entries each, FIFO order + increasing acceptance IDs.
    std::vector<std::string> order;
    std::vector<std::uint64_t> ids;
    const auto business = [&](const CallbackRequest& callback) {
        order.push_back(callback.path);
        ids.push_back(callback.id);
    };
    const auto drain_one = chain.drain(business);
    TEST_ASSERT(drain_one.executed == 2 && chain.size() == 2, "budget 2 per pump");
    const auto drain_two = chain.drain(business);
    TEST_ASSERT(drain_two.executed == 2 && chain.size() == 0, "second pump drains rest");
    TEST_ASSERT(order == std::vector<std::string>({"/a", "/b", "/c", "/d"}),
                "fifo order");
    TEST_ASSERT(ids == std::vector<std::uint64_t>({1, 2, 3, 4}), "ids ascending");
    TEST_ASSERT(chain.executed_count() == 4, "executed counter");

    // hysteresis: after draining below the warning line, crossing it again warns once more.
    chain.push(make("/x"));
    chain.push(make("/y"));
    TEST_ASSERT(chain.push(make("/z")).high_watermark, "alarm re-arms after fall");

    // handler throws: counted as failed, chain stays live (remaining budget continues this tick, leftovers next tick).
    const auto fail_on_x = [&](const CallbackRequest& callback) {
        if (callback.path == "/x") {
            throw std::runtime_error("boom on x");
        }
        business(callback);
    };
    const auto throwing_stats = chain.drain(fail_on_x);
    TEST_ASSERT(throwing_stats.failed == 1, "throw counted failed");
    TEST_ASSERT(throwing_stats.executed == 1, "same-pump budget continues after throw");
    TEST_ASSERT(chain.failed_count() == 1, "failed counter");
    TEST_ASSERT(chain.size() == 1, "tail still queued");
    const auto tail = chain.drain(business);
    TEST_ASSERT(tail.executed == 1 && tail.failed == 0, "tail drained cleanly");

    // backlog expiry: late callbacks are not executed, but dropped and counted (the channel side retries to fill the gap).
    chain.push(make("/stale"));
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    const auto stale_stats = chain.drain(business);
    TEST_ASSERT(stale_stats.expired == 1 && stale_stats.executed == 0,
                "stale dropped");
    TEST_ASSERT(chain.expired_count() == 1, "expired counter");
    TEST_ASSERT(chain.size() == 0, "nothing left");

    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 14. callback route real wiring: enqueue 202 / at cap 429 / body fidelity on drain ----

bool test_http_callback_route_202_and_429() {
    std::cout << "Running: test_http_callback_route_202_and_429..." << std::endl;

    RecordingObserver observer;
    HttpIngressConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    auto ingress = interfaces::makeHttpIngressServer(config);

    CallbackChainConfig chain_config;
    chain_config.cap = 2;
    chain_config.high_watermark = 2;
    chain_config.max_per_pump = 8;
    CallbackChain chain(chain_config);
    const CallbackVerifier verifier("test-secret");
    install_callback_route(*ingress, chain, verifier);
    ingress->setObserver(&observer);
    ingress->start();
    TEST_ASSERT(ingress->listenPort() != 0, "port assigned");

    // The ingress answers once per connection (Connection: close) — three back-to-back requests, one connection each.
    std::string response;
    auto post = [&](const std::string& body) {
        response.clear();
        HttpTestClient client;
        if (!client.connect("127.0.0.1", ingress->listenPort())) {
            return false;
        }
        const std::string frame = signed_callback_frame(body, "test-secret");
        client.sendAll({frame.begin(), frame.end()});
        return pump_until(*ingress,
                          [&] { return client.recvHttpResponse(response); }, 2000);
    };
    TEST_ASSERT(post("payload-one"), "first response");
    TEST_ASSERT(response.find("202") != std::string::npos, "first accepted 202");
    TEST_ASSERT(post("payload-two"), "second response");
    TEST_ASSERT(response.find("202") != std::string::npos, "second accepted 202");
    TEST_ASSERT(post("payload-three"), "third response");
    TEST_ASSERT(response.find("429") != std::string::npos, "third backpressured 429");

    TEST_ASSERT(chain.size() == 2, "two queued");
    TEST_ASSERT(chain.rejected_count() == 1, "one rejected");

    // drain: the handler sees exactly the two accepted entries, FIFO order + byte-identical bodies (signature input preserved).
    std::vector<std::vector<std::uint8_t>> bodies;
    const auto stats = chain.drain(
        [&](const CallbackRequest& callback) { bodies.push_back(callback.body); });
    TEST_ASSERT(stats.executed == 2, "business saw exactly two");
    const std::vector<std::uint8_t> one{'p', 'a', 'y', 'l', 'o', 'a', 'd', '-', 'o', 'n', 'e'};
    const std::vector<std::uint8_t> two{'p', 'a', 'y', 'l', 'o', 'a', 'd', '-', 't', 'w', 'o'};
    TEST_ASSERT(bodies.size() == 2 && bodies[0] == one, "first body verbatim");
    TEST_ASSERT(bodies[1] == two, "second body verbatim");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 15. raw frame preservation (signature fidelity): raw_request byte-identical, header names in original casing,
//          body exactly the declared length (no pipelined trailing bytes swallowed) ----

bool test_raw_request_retained_verbatim() {
    std::cout << "Running: test_raw_request_retained_verbatim..." << std::endl;

    RecordingObserver observer;
    HttpIngressConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    auto ingress = interfaces::makeHttpIngressServer(config);

    CallbackChain chain;
    ingress->setHttpRoute("/callbacks", [&chain](const HttpRequest& request) {
        HttpResponse response;
        const auto result = chain.push(interfaces::snapshot(request));
        response.status = result.accepted ? 202 : 429;
        response.reason = result.accepted ? "Accepted" : "Too Many Requests";
        const std::string body =
            result.accepted ? "accepted\n" : "callback backlog full\n";
        response.body.assign(body.begin(), body.end());
        return response;
    });
    ingress->setObserver(&observer);
    ingress->start();
    TEST_ASSERT(ingress->listenPort() != 0, "port assigned");

    // binary body (multibyte UTF-8 and NUL, 6-byte declared length); the same write appends
    // pipelined trailing bytes — neither raw nor body may swallow them (the hash is computed over the declared body length).
    const std::vector<std::uint8_t> payload{0x70, 0x61, 0xC3, 0xA9, 0x79, 0x00};
    std::vector<std::uint8_t> wire;
    const auto push_str = [&wire](const std::string& text) {
        wire.insert(wire.end(), text.begin(), text.end());
    };
    push_str("POST /callbacks HTTP/1.1\r\n"
             "Host: localhost\r\n"
             "X-Signature: abc123DEF\r\n"
             "Content-Length: 6\r\n"
             "\r\n");
    wire.insert(wire.end(), payload.begin(), payload.end());
    const std::vector<std::uint8_t> expected_raw = wire;  // request line + headers + body (original casing)
    const std::vector<std::uint8_t> trailing{'T', 'R', 'A', 'I', 'L'};
    wire.insert(wire.end(), trailing.begin(), trailing.end());

    HttpTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");
    client.sendAll(wire);
    std::string response;
    TEST_ASSERT(pump_until(*ingress, [&] { return client.recvHttpResponse(response); },
                           2000),
                "response received");
    TEST_ASSERT(response.find("202") != std::string::npos, "accepted 202");

    std::optional<CallbackRequest> captured;
    const auto stats = chain.drain(
        [&](const CallbackRequest& callback) { captured = callback; });
    TEST_ASSERT(stats.executed == 1, "one callback drained");
    TEST_ASSERT(captured.has_value(), "captured");
    TEST_ASSERT(captured->raw_request == expected_raw,
                "raw frame verbatim (head + declared body only)");
    TEST_ASSERT(captured->body == payload, "body bytes verbatim");
    bool signature_header_kept = false;
    for (const auto& [name, value] : captured->headers) {
        if (name == "x-signature" && value == "abc123DEF") {
            signature_header_kept = true;
        }
    }
    TEST_ASSERT(signature_header_kept, "parsed header lowercased, value intact");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 17. callback signature gate: positive case enters the chain; missing/bad signature or length mismatch does not ----

bool test_callback_signature_gate() {
    std::cout << "Running: test_callback_signature_gate..." << std::endl;

    RecordingObserver observer;
    HttpIngressConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    auto ingress = interfaces::makeHttpIngressServer(config);

    CallbackChainConfig chain_config;
    chain_config.cap = 2;
    CallbackChain chain(chain_config);
    const CallbackVerifier verifier("channel-secret");
    install_callback_route(*ingress, chain, verifier);
    ingress->setObserver(&observer);
    ingress->start();
    TEST_ASSERT(ingress->listenPort() != 0, "port assigned");

    const std::string body = binary_callback_body();
    const std::string valid = signed_callback_frame(body, "channel-secret");
    std::string response;
    auto post = [&](const std::string& frame) {
        response.clear();
        HttpTestClient client;
        if (!client.connect("127.0.0.1", ingress->listenPort())) {
            return false;
        }
        client.sendAll({frame.begin(), frame.end()});
        return pump_until(*ingress,
                          [&] { return client.recvHttpResponse(response); }, 2000);
    };

    TEST_ASSERT(post(valid), "valid response received");
    TEST_ASSERT(response.find("202") != std::string::npos, "valid signature accepted");

    std::string tampered = valid;
    const std::size_t scheme_at = tampered.find("hmac-sha256=");
    TEST_ASSERT(scheme_at != std::string::npos && scheme_at + 12 < tampered.size(),
                "signature digest found");
    tampered[scheme_at + 12] = tampered[scheme_at + 12] == '0' ? '1' : '0';
    TEST_ASSERT(post(tampered), "tampered response received");
    TEST_ASSERT(response.find("401") != std::string::npos, "tampered signature rejected");

    TEST_ASSERT(post(unsigned_callback_frame(body)), "missing response received");
    TEST_ASSERT(response.find("401") != std::string::npos, "missing signature rejected");

    std::string malformed = unsigned_callback_frame(body);
    malformed.insert(malformed.rfind("\r\n\r\n"),
                     "\r\nX-Signature: hmac-sha256=not-hex");
    TEST_ASSERT(post(malformed), "malformed response received");
    TEST_ASSERT(response.find("403") != std::string::npos, "malformed rejected");

    // body bytes modified, Content-Length and signature header untouched → 401: the verification hash covers the declared body length.
    std::string body_tampered = valid;
    body_tampered.back() = static_cast<char>(body_tampered.back() ^ 0x01);
    TEST_ASSERT(post(body_tampered), "body-tamper response received");
    TEST_ASSERT(response.find("401") != std::string::npos, "body tamper rejected");

    // The declared != actual length negative case can only be covered at unit level (see 18): the ingress reads exactly the declared
    // byte count before dispatch — too large and the request never completes (hangs until requestTimeout →
    // 408, see 16); too small and the body is truncated to the declared length. Neither form reaches the verifier
    // Content-Length comparison (the old case hung waiting for a byte that never came, so it was removed).

    TEST_ASSERT(chain.size() == 1, "only valid callback accepted");
    TEST_ASSERT(chain.rejected_count() == 0, "security rejects bypass the chain");
    std::string captured_raw;
    const auto stats = chain.drain([&](const CallbackRequest& callback) {
        captured_raw.assign(callback.raw_request.begin(), callback.raw_request.end());
    });
    TEST_ASSERT(stats.executed == 1, "one verified callback drained");
    TEST_ASSERT(captured_raw == valid, "drained raw frame preserved");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 18. signature Reason matrix: each of 8 rejection reasons attributed once, no conflation
//      (SignatureHeaderMissing goes through the real chain, see 17) ----

bool test_callback_verifier_reason_matrix() {
    std::cout << "Running: test_callback_verifier_reason_matrix..." << std::endl;

    const std::string body = binary_callback_body();
    const CallbackVerifier verifier("channel-secret");
    const auto fx = callback_fixture(body, "channel-secret");
    TEST_ASSERT(verifier.verify(fx.request).valid, "fixture self-consistent");

    // fixed-length digest + constant-time comparison: a valid digest passes the gate.
    const auto ok = verifier.verify(fx.request);
    TEST_ASSERT(ok.valid && ok.status == 202, "valid accepted 202");

    // digest out of sync with the body (flipping the same byte in body and raw = tampering in flight) → SignatureMismatch 401.
    HttpRequest body_tampered = fx.request;
    body_tampered.body.back() = static_cast<std::uint8_t>(body_tampered.body.back() ^ 0x01);
    body_tampered.raw_request.back() =
        static_cast<std::uint8_t>(body_tampered.raw_request.back() ^ 0x01);
    const auto tampered = verifier.verify(body_tampered);
    TEST_ASSERT(!tampered.valid && tampered.status == 401 &&
                    tampered.reason == CallbackVerifier::Reason::SignatureMismatch,
                "body tamper -> SignatureMismatch 401");

    // wrong secret (same request signed with a different secret) → SignatureMismatch 401.
    const CallbackVerifier wrong_secret("other-secret");
    const auto wrong = wrong_secret.verify(fx.request);
    TEST_ASSERT(!wrong.valid && wrong.status == 401 &&
                    wrong.reason == CallbackVerifier::Reason::SignatureMismatch,
                "wrong secret -> SignatureMismatch 401");

    // digest computed over the whole frame including the signature header line (channel ignored the strip contract) → SignatureMismatch
    // 401: proves the verification input is really the frame with the x-signature line stripped.
    const std::string frame_no_sig("POST /callbacks HTTP/1.1\r\n"
                                   "Host: localhost\r\n"
                                   "Content-Length: " + std::to_string(body.size()) +
                                   "\r\n\r\n" + body);
    const std::string separator("\r\n\r\n");
    const std::size_t sep_at = frame_no_sig.rfind(separator);
    const std::string frame_with_sig = frame_no_sig.substr(0, sep_at + 2) +
                                       "X-Signature: hmac-sha256=" +
                                       std::string(64, '0') +
                                       frame_no_sig.substr(sep_at);
    HttpRequest header_included = fx.request;
    std::string raw_with_sig(frame_with_sig.begin(), frame_with_sig.end());
    header_included.raw_request.assign(raw_with_sig.begin(), raw_with_sig.end());
    for (auto& [name, value] : header_included.headers) {
        if (name == "x-signature") {
            value = "hmac-sha256=" + apollo::utils::HMAC::sha256(
                                          "channel-secret", raw_with_sig.data(),
                                          raw_with_sig.size());
        }
    }
    const auto header_included_result = verifier.verify(header_included);
    TEST_ASSERT(!header_included_result.valid && header_included_result.status == 401 &&
                    header_included_result.reason ==
                        CallbackVerifier::Reason::SignatureMismatch,
                "signature over header-bearing frame rejected");

    // scheme prefix is case-insensitive (common in channel clients) → still accepted.
    HttpRequest upper_scheme = fx.request;
    for (auto& [name, value] : upper_scheme.headers) {
        if (name == "x-signature") {
            value = "HMAC-SHA256=" + fx.digest;
        }
    }
    std::string upper_raw(upper_scheme.raw_request.begin(),
                          upper_scheme.raw_request.end());
    upper_raw.replace(upper_raw.find("hmac-sha256="), 12, "HMAC-SHA256=");
    upper_scheme.raw_request.assign(upper_raw.begin(), upper_raw.end());
    TEST_ASSERT(verifier.verify(upper_scheme).valid,
                "uppercase scheme prefix accepted");

    // duplicate signature header (ambiguous signature surface) → SignatureHeaderAmbiguous 403.
    HttpRequest ambiguous = fx.request;
    ambiguous.headers.emplace_back("x-signature", "hmac-sha256=" + fx.digest);
    const auto ambiguous_result = verifier.verify(ambiguous);
    TEST_ASSERT(!ambiguous_result.valid && ambiguous_result.status == 403 &&
                    ambiguous_result.reason ==
                        CallbackVerifier::Reason::SignatureHeaderAmbiguous,
                "duplicate signature header -> ambiguous 403");

    // digest not 64 hex digits → SignatureMalformed 403.
    HttpRequest short_digest = fx.request;
    for (auto& [name, value] : short_digest.headers) {
        if (name == "x-signature") {
            value = "hmac-sha256=" + fx.digest.substr(0, 63);
        }
    }
    const auto short_result = verifier.verify(short_digest);
    TEST_ASSERT(!short_result.valid && short_result.status == 403 &&
                    short_result.reason == CallbackVerifier::Reason::SignatureMalformed,
                "63-char digest -> SignatureMalformed 403");

    // wrong scheme prefix → SignatureHeaderMalformed 403.
    HttpRequest bad_scheme = fx.request;
    for (auto& [name, value] : bad_scheme.headers) {
        if (name == "x-signature") {
            value = "sha256=" + fx.digest;
        }
    }
    const auto bad_scheme_result = verifier.verify(bad_scheme);
    TEST_ASSERT(!bad_scheme_result.valid && bad_scheme_result.status == 403 &&
                    bad_scheme_result.reason ==
                        CallbackVerifier::Reason::SignatureHeaderMalformed,
                "wrong scheme -> SignatureHeaderMalformed 403");

    // missing Content-Length → ContentLengthMissing 403.
    HttpRequest no_length = fx.request;
    for (auto it = no_length.headers.begin(); it != no_length.headers.end(); ++it) {
        if (it->first == "content-length") {
            no_length.headers.erase(it);
            break;
        }
    }
    const auto no_length_result = verifier.verify(no_length);
    TEST_ASSERT(!no_length_result.valid && no_length_result.status == 403 &&
                    no_length_result.reason == CallbackVerifier::Reason::ContentLengthMissing,
                "missing content-length -> ContentLengthMissing 403");

    // declared body length beyond the size_t range (30 bits) → judged malformed rather than a wraparound match →
    // ContentLengthMismatch 403 (overflow protection, see exact_size).
    HttpRequest huge_length = fx.request;
    for (auto& [name, value] : huge_length.headers) {
        if (name == "content-length") {
            value.assign(30, '9');
        }
    }
    const auto huge_result = verifier.verify(huge_length);
    TEST_ASSERT(!huge_result.valid && huge_result.status == 403 &&
                    huge_result.reason == CallbackVerifier::Reason::ContentLengthMismatch,
                "oversized content-length -> ContentLengthMismatch 403");

    // raw and body facets disagree (trailing byte is not part of the body) → RawFrameMismatch 403.
    HttpRequest raw_diverged = fx.request;
    raw_diverged.raw_request.back() =
        static_cast<std::uint8_t>(raw_diverged.raw_request.back() ^ 0x01);
    const auto raw_result = verifier.verify(raw_diverged);
    TEST_ASSERT(!raw_result.valid && raw_result.status == 403 &&
                    raw_result.reason == CallbackVerifier::Reason::RawFrameMismatch,
                "raw/body divergence -> RawFrameMismatch 403");

    // empty raw facet → RawFrameMismatch 403 (no raw frame means no verification input).
    HttpRequest no_raw = fx.request;
    no_raw.raw_request.clear();
    const auto no_raw_result = verifier.verify(no_raw);
    TEST_ASSERT(!no_raw_result.valid && no_raw_result.status == 403 &&
                    no_raw_result.reason == CallbackVerifier::Reason::RawFrameMismatch,
                "empty raw frame -> RawFrameMismatch 403");

    // secret not configured → SecretNotConfigured 403 (no callback accepted).
    const CallbackVerifier no_secret("");
    const auto no_secret_result = no_secret.verify(fx.request);
    TEST_ASSERT(!no_secret_result.valid && no_secret_result.status == 403 &&
                    no_secret_result.reason ==
                        CallbackVerifier::Reason::SecretNotConfigured,
                "unset secret -> SecretNotConfigured 403");

    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 16. request timeout budget: not complete within T of the first byte → 408 + disconnect; complete requests unaffected ----

bool test_request_timeout_408() {
    std::cout << "Running: test_request_timeout_408..." << std::endl;

    RecordingObserver observer;
    HttpIngressConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.requestTimeout = std::chrono::milliseconds(300);
    auto ingress = interfaces::makeHttpIngressServer(config);
    ingress->setHttpRoute("/health", [](const HttpRequest&) {
        HttpResponse response;
        const std::string body = "{\"status\":\"ok\"}\n";
        response.body.assign(body.begin(), body.end());
        return response;
    });
    ingress->setObserver(&observer);
    ingress->start();
    TEST_ASSERT(ingress->listenPort() != 0, "port assigned");

    // slow client: headers complete + declared body length 5, body never sent → 408 + disconnect at the 300ms deadline.
    HttpTestClient slow;
    TEST_ASSERT(slow.connect("127.0.0.1", ingress->listenPort()), "slow connected");
    const std::string partial = "POST /health HTTP/1.1\r\n"
                                "Host: localhost\r\n"
                                "Content-Length: 5\r\n"
                                "\r\n";
    slow.sendAll({partial.begin(), partial.end()});
    pump_rounds(*ingress, 700);  // past the 300ms deadline: 408 generated and written out (tick interval ≥2ms)
    std::string response;
    TEST_ASSERT(slow.recvHttpResponse(response), "408 response received");
    TEST_ASSERT(response.find("408") != std::string::npos, "408 status");
    TEST_ASSERT(response.find("request timeout") != std::string::npos,
                "reason body");
    TEST_ASSERT(slow.waitEof(2000), "connection closed after timeout");

    // a complete request on the same ingress is not harmed by the budget (fast client still gets 200, zero false positives).
    HttpTestClient fast;
    TEST_ASSERT(fast.connect("127.0.0.1", ingress->listenPort()), "fast connected");
    fast.sendAll(plain_request("GET", "/health"));
    std::string fast_response;
    TEST_ASSERT(pump_until(*ingress,
                           [&] { return fast.recvHttpResponse(fast_response); },
                           2000),
                "fast response received");
    TEST_ASSERT(fast_response.find("200") != std::string::npos, "no false positive");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

#endif // !_WIN32

} // namespace

int main() {
#if !defined(_WIN32)
    const struct {
        const char* name;
        bool (*fn)();
    } cases[] = {
        {"http_get_health", test_http_get_health},
        {"http_post_echo", test_http_post_echo},
        {"handler_throw_500", test_handler_throw_500},
        {"ws_upgrade_on_ws_route", test_ws_upgrade_on_ws_route},
        {"plain_get_on_ws_route_rejected", test_plain_get_on_ws_route_rejected},
        {"ws_upgrade_on_http_route_rejected", test_ws_upgrade_on_http_route_rejected},
        {"unknown_path_404", test_unknown_path_404},
        {"header_too_large_431", test_header_too_large_431},
        {"body_too_large_413", test_body_too_large_413},
        {"https_roundtrip", test_https_roundtrip},
        {"parallel_listeners_disjoint_ids", test_parallel_listeners_disjoint_ids},
        {"port_conflict_start_throws", test_port_conflict_start_throws},
        {"callback_chain_bounded_single_writer", test_callback_chain_bounded_single_writer},
        {"http_callback_route_202_and_429", test_http_callback_route_202_and_429},
        {"raw_request_retained_verbatim", test_raw_request_retained_verbatim},
        {"request_timeout_408", test_request_timeout_408},
        {"callback_signature_gate", test_callback_signature_gate},
        {"callback_verifier_reason_matrix", test_callback_verifier_reason_matrix},
    };
    int failures = 0;
    for (const auto& c : cases) {
        if (!c.fn()) {
            ++failures;
        }
    }
    if (failures != 0) {
        std::cerr << failures << "/" << sizeof(cases) / sizeof(cases[0])
                  << " cases FAILED" << std::endl;
        return 1;
    }
    std::cout << "All " << sizeof(cases) / sizeof(cases[0]) << " cases passed." << std::endl;
    return 0;
#else
    std::cout << "interfaces http ingress tests: skipped on Windows (POSIX only)" << std::endl;
    return 0;
#endif
}
