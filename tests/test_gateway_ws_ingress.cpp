// gateway WS/WSS ingress real-wiring test (L45 batch 3; real sockets on localhost).
//
// Coverage:
//   1. ws upgrade round-trip: GET /game → 101 (with computed Accept) → masked
//      binary frame (payload = link Frame) → observer Opened+Packet; send →
//      unmasked binary frame back (payload = link Frame);
//   2. unmatched path → 400 no such route + disconnect, with no observer events;
//   3. illegal upgrade (POST) → 400 invalid websocket upgrade;
//   4. garbage byte stream (no header terminator, over the 8 KiB cap) → 400;
//   5. ws ping → pong acknowledgement; peer close → close echo + NormalClose event;
//   6. text frame (out-of-contract payload) → TransportError disconnect;
//   7. wss round-trip: same upgrade and frame semantics over the TLS transport (self-signed fixture);
//   8. fan-in ID ranges: TCP (base 0) + WS (base 1<<40) installed together, disjoint IDs, send routed back to its own listener;
//   9. WSS config missing credentials → GatewayServer assembly throws (no silent downgrade to plaintext);
//  10. GatewayServer full-chain e2e: config.wsPort starts a WS listener, a real ws client
//      PING (netlink frame) → dispatch → PONG reply (ws binary frame);
//  11. bounded backlog: after upgrade, outbound residue on a business connection exceeds the cap → SlowConsumer kick
//      (client does not read; 8 MiB flooded in);
//  12. WSS end-to-end (L61): three parallel listeners (TCP + WS + WSS with disjoint ID ranges, plaintext/TLS
//      coexisting); a verifying client (trust anchor + hostname) completes the handshake → 101 → over the encrypted channel
//      masked binary PING → PONG echoing the original timestamp;
//  13. WSS disconnect and reconnect: reconnect within the retention window carrying the old session ID to recover the same ID (login/session admission
//      lands on the WSS session);
//  14. WSS disconnect → TCP plaintext ingress recovers the same session ID (sessions are transport-independent);
//  15. WSS untrusted certificate chain → fatal handshake (verification code readable), no game session surface;
//  16. WSS hostname mismatch → fatal handshake (verification code readable), no game session surface;
//  17. WSS credential config negative cases: missing file / non-PEM content → assembly throws with a readable reason.
//
// No claim of delivery: protocol-update and migration-route refresh acceptance close out in the P3/P5 update and migration domains
// (their evidence is not in this file).
//
// Windows: the link TCP/TLS transport is not part of the M1 batch (POSIX only) — the test body is a no-op there.

#include "gateway/gateway_server.hpp"
#include "gateway/ingress/client_ingress_server.hpp"
#include "gateway/ingress/ingress_fan_in.hpp"
#include "gateway/ingress/tcp_client_ingress_server.hpp"
#include "gateway/ingress/ws_client_ingress_server.hpp"
#include "apollo/net/link/frame.hpp"
#include "apollo/net/tls/tls_transport.hpp"
#include "apollo/net/ws/frame.hpp"
#include "apollo/net/ws/handshake.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"
#include "tls_test_support.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <iostream>
#include <mutex>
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

namespace netlink = apollo::net::link;
namespace ws = apollo::net::ws;
using gateway::ConnectionID;
using gateway::DisconnectReason;

enum class EventKind { Opened, Packet, Closed };

struct RecordedEvent {
    EventKind kind{EventKind::Closed};
    ConnectionID connectionId{0};
    gateway::ClientEndpoint endpoint;
    DisconnectReason reason{DisconnectReason::TransportError};
    std::vector<std::uint8_t> payload;
};

class RecordingObserver final : public gateway::IClientIngressObserver {
public:
    void onConnectionOpened(ConnectionID connectionId,
                            const gateway::ClientEndpoint& endpoint) override {
        std::lock_guard<std::mutex> lock(mutex_);
        events_.push_back({EventKind::Opened, connectionId, endpoint,
                           DisconnectReason::NormalClose, {}});
    }

    void onPacketReceived(ConnectionID connectionId,
                          std::span<const std::uint8_t> payload) override {
        std::lock_guard<std::mutex> lock(mutex_);
        events_.push_back({EventKind::Packet, connectionId, {},
                           DisconnectReason::NormalClose,
                           {payload.begin(), payload.end()}});
    }

    void onConnectionClosed(ConnectionID connectionId, DisconnectReason reason) override {
        std::lock_guard<std::mutex> lock(mutex_);
        events_.push_back({EventKind::Closed, connectionId, {}, reason, {}});
    }

    void onConnectionIdle(ConnectionID) override {}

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
bool pump_until(gateway::ClientIngressServer& ingress, Pred pred, int timeoutMs) {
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

// Pump for a fixed duration (acknowledgement surfaces with no observer events: pong/close echo/400 are written inside the pump).
void pump_rounds(gateway::ClientIngressServer& ingress, int durationMs) {
    pump_until(ingress, [] { return false; }, durationMs);
}

std::vector<std::uint8_t> frame_bytes(std::uint32_t seq, std::uint8_t flags,
                                      const std::vector<std::uint8_t>& payload) {
    std::vector<std::uint8_t> out;
    netlink::append_frame(out, seq, flags, payload);
    return out;
}

// Free-port probe (port 0 means "listener disabled" at the GatewayConfig layer; the test needs a real port).
std::uint16_t probe_free_port() {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    std::uint16_t port = 0;
    if (fd >= 0) {
        ::sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = 0;
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (::bind(fd, reinterpret_cast<::sockaddr*>(&addr), sizeof addr) == 0) {
            socklen_t len = sizeof addr;
            if (::getsockname(fd, reinterpret_cast<::sockaddr*>(&addr), &len) == 0) {
                port = ntohs(addr.sin_port);
            }
        }
        ::close(fd);
    }
    return port;
}

// ---- ws test client (blocking sockets; standalone implementation, does not reuse the code under test send/recv path) ----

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

// Client → server frame (must be masked).
void append_masked_frame(std::vector<std::uint8_t>& out, ws::OpCode opcode, bool fin,
                         const std::uint8_t* payload, std::size_t size, std::uint8_t mask_key) {
    out.push_back((fin ? 0x80 : 0x00) | static_cast<std::uint8_t>(opcode));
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

class WsTestClient {
public:
    ~WsTestClient() { close(); }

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

    // underlying descriptor (slow-reader kick teardown surface: alternate pumping with large-block draining).
    int fd() const { return fd_; }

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

std::unique_ptr<gateway::ClientIngressServer> make_game_ws_ingress(
    RecordingObserver& observer, apollo::net::tls::TlsServerContext* tls = nullptr) {
    gateway::WsIngressConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.path = "/game";
    config.tls = tls;
    auto ingress = gateway::makeWsClientIngressServer(config);
    ingress->setObserver(&observer);
    ingress->start();
    return ingress;
}

// ---- 1. ws upgrade round-trip ----

bool test_ws_upgrade_roundtrip() {
    std::cout << "Running: test_ws_upgrade_roundtrip..." << std::endl;

    RecordingObserver observer;
    auto ingress = make_game_ws_ingress(observer);
    TEST_ASSERT(ingress->listenPort() != 0, "ephemeral port assigned");

    WsTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");
    client.sendAll(upgrade_request("GET", "/game"));

    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Opened) == 1; },
                           2000),
                "opened after upgrade");
    std::string response;
    TEST_ASSERT(client.recvHttpResponse(response), "101 response received");
    TEST_ASSERT(response.find("101") != std::string::npos, "switching protocols");
    TEST_ASSERT(response.find("Sec-WebSocket-Accept: "
                              + ws::compute_accept_key(kClientKey)) != std::string::npos,
                "accept key computed");

    // PING protocol packet (MessageHeader+body) into a link frame into a ws binary frame.
    apollo::protocol::Ping ping;
    ping.timestamp = 4242;
    const auto packet = apollo::protocol::MessageCodec::encode(ping, 0);
    const auto link_frame = frame_bytes(1, 0, packet);
    std::vector<std::uint8_t> ws_frame;
    append_masked_frame(ws_frame, ws::OpCode::kBinary, true, link_frame.data(),
                        link_frame.size(), 0x3c);
    client.sendAll(ws_frame);

    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Packet) == 1; },
                           2000),
                "packet reached observer");
    auto events = observer.snapshot();
    TEST_ASSERT(events.size() == 2, "opened + packet events");
    TEST_ASSERT(events[1].payload == packet, "netlink payload intact");
    const auto connection_id = events[0].connectionId;

    // outbound: send → unmasked binary frame, payload = link Frame.
    const std::vector<std::uint8_t> reply{0xAA, 0xBB, 0xCC};
    ingress->send(connection_id, reply);
    pump_rounds(*ingress, 100);
    std::uint8_t opcode = 0;
    std::vector<std::uint8_t> frame_payload;
    TEST_ASSERT(client.recvWsFrame(opcode, frame_payload), "ws frame received");
    TEST_ASSERT(opcode == static_cast<std::uint8_t>(ws::OpCode::kBinary),
                "reply is binary frame");
    netlink::FrameParser net_parser;
    const auto net_outcome = net_parser.feed(frame_payload);
    TEST_ASSERT(!net_outcome.fatal && net_outcome.frames.size() == 1, "link frame intact");
    TEST_ASSERT(net_outcome.frames[0].payload == reply, "payload intact");

    client.close();
    TEST_ASSERT(pump_until(*ingress,
                           [&] { return observer.count(EventKind::Closed) == 1; }, 2000),
                "closed on eof");
    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 2. unmatched path → 400 + disconnect + no events ----

bool test_ws_wrong_path_rejected() {
    std::cout << "Running: test_ws_wrong_path_rejected..." << std::endl;

    RecordingObserver observer;
    auto ingress = make_game_ws_ingress(observer);

    WsTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");
    client.sendAll(upgrade_request("GET", "/admin"));

    pump_rounds(*ingress, 300);  // 400 is written inside the pump, then the connection is torn down
    std::string response;
    TEST_ASSERT(client.recvHttpResponse(response), "reject response received");
    TEST_ASSERT(response.find("400") != std::string::npos, "400 status");
    TEST_ASSERT(response.find("no such route") != std::string::npos, "reason body");
    TEST_ASSERT(client.waitEof(2000), "connection closed after reject");
    TEST_ASSERT(observer.snapshot().empty(), "no observer events for rejected upgrade");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 3. illegal upgrade (POST) → 400 ----

bool test_ws_invalid_upgrade_rejected() {
    std::cout << "Running: test_ws_invalid_upgrade_rejected..." << std::endl;

    RecordingObserver observer;
    auto ingress = make_game_ws_ingress(observer);

    WsTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");
    client.sendAll(upgrade_request("POST", "/game"));

    pump_rounds(*ingress, 300);
    std::string response;
    TEST_ASSERT(client.recvHttpResponse(response), "reject response received");
    TEST_ASSERT(response.find("400") != std::string::npos, "400 status");
    TEST_ASSERT(response.find("invalid websocket upgrade") != std::string::npos,
                "reason body");
    TEST_ASSERT(client.waitEof(2000), "connection closed after reject");
    TEST_ASSERT(observer.snapshot().empty(), "no observer events");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 4. garbage byte stream (over the header cap) → 400 ----

bool test_ws_garbage_rejected() {
    std::cout << "Running: test_ws_garbage_rejected..." << std::endl;

    RecordingObserver observer;
    auto ingress = make_game_ws_ingress(observer);

    WsTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");
    std::vector<std::uint8_t> garbage(9 * 1024, 'x');  // over the 8 KiB handshake header cap
    client.sendAll(garbage);

    pump_rounds(*ingress, 300);
    std::string response;
    TEST_ASSERT(client.recvHttpResponse(response), "reject response received");
    TEST_ASSERT(response.find("400") != std::string::npos, "400 status");
    TEST_ASSERT(observer.snapshot().empty(), "no observer events");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 5. ws ping → pong；close → echo + NormalClose ----

bool test_ws_ping_close_control() {
    std::cout << "Running: test_ws_ping_close_control..." << std::endl;

    RecordingObserver observer;
    auto ingress = make_game_ws_ingress(observer);

    WsTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");
    client.sendAll(upgrade_request("GET", "/game"));
    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Opened) == 1; },
                           2000),
                "opened");
    std::string response;
    TEST_ASSERT(client.recvHttpResponse(response) && response.find("101") != std::string::npos,
                "upgraded");

    // ping → pong (original payload returned unmasked).
    const std::uint8_t hb[] = "hb";
    std::vector<std::uint8_t> ping_frame;
    append_masked_frame(ping_frame, ws::OpCode::kPing, true, hb, 2, 0x55);
    client.sendAll(ping_frame);
    pump_rounds(*ingress, 100);
    std::uint8_t opcode = 0;
    std::vector<std::uint8_t> payload;
    TEST_ASSERT(client.recvWsFrame(opcode, payload), "pong received");
    TEST_ASSERT(opcode == static_cast<std::uint8_t>(ws::OpCode::kPong), "pong opcode");
    TEST_ASSERT(payload.size() == 2 && payload[0] == 'h' && payload[1] == 'b',
                "ping payload echoed");

    // close(1000) → close echo + NormalClose event.
    const std::uint8_t close_code[] = {0x03, 0xE8};
    std::vector<std::uint8_t> close_frame;
    append_masked_frame(close_frame, ws::OpCode::kClose, true, close_code, 2, 0x66);
    client.sendAll(close_frame);
    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Closed) == 1; },
                           2000),
                "closed event fired");
    TEST_ASSERT(client.recvWsFrame(opcode, payload), "close echo received");
    TEST_ASSERT(opcode == static_cast<std::uint8_t>(ws::OpCode::kClose), "close opcode");
    TEST_ASSERT(payload.size() == 2 && payload[0] == 0x03 && payload[1] == 0xE8,
                "close code echoed");
    const auto closed = observer.snapshot();
    TEST_ASSERT(closed.back().reason == DisconnectReason::NormalClose, "normal close reason");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 6. text frame = out-of-contract payload → TransportError disconnect ----

bool test_ws_text_frame_rejected() {
    std::cout << "Running: test_ws_text_frame_rejected..." << std::endl;

    RecordingObserver observer;
    auto ingress = make_game_ws_ingress(observer);

    WsTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");
    client.sendAll(upgrade_request("GET", "/game"));
    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Opened) == 1; },
                           2000),
                "opened");

    const std::uint8_t text[] = "hello";
    std::vector<std::uint8_t> text_frame;
    append_masked_frame(text_frame, ws::OpCode::kText, true, text, 5, 0x77);
    client.sendAll(text_frame);

    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Closed) == 1; },
                           2000),
                "closed event fired");
    const auto events = observer.snapshot();
    TEST_ASSERT(events.back().reason == DisconnectReason::TransportError,
                "text frame is transport error");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 7. wss round-trip (same semantics over the TLS transport) ----

bool test_wss_roundtrip() {
    std::cout << "Running: test_wss_roundtrip..." << std::endl;

    const std::string dir = "/tmp/apollo-ws-ingress-tests-" + std::to_string(::getpid());
    TEST_ASSERT(::system(("mkdir -p " + dir).c_str()) == 0, "cert dir created");
    const auto certs = tls_test_support::generate_self_signed(dir, "wss", "localhost");
    TEST_ASSERT(certs.error.empty(), "self-signed cert generated");

    apollo::net::tls::TlsServerContext tls_context;
    const auto loaded = tls_context.load(certs.cert_path, certs.key_path);
    TEST_ASSERT(loaded.ok, "tls context loaded");

    RecordingObserver observer;
    auto ingress = make_game_ws_ingress(observer, &tls_context);
    TEST_ASSERT(ingress->listenPort() != 0, "ephemeral port assigned");

    tls_test_support::TlsClient client;
    std::string error;
    TEST_ASSERT(client.start("127.0.0.1", ingress->listenPort(), error), "tls client started");

    // The TLS client drains the non-blocking buffer (called each tick from the pump loop).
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

    // upgrade request (TLS short writes are absorbed by the pump loop).
    const auto request = upgrade_request("GET", "/game");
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
        TEST_ASSERT(sent, "upgrade request sent over tls");
    }

    const auto upgraded = pump_until(*ingress, [&] {
        drain_tls(stream);
        return observer.count(EventKind::Opened) == 1;
    }, 5000);
    TEST_ASSERT(upgraded, "opened over wss");
    // The 101 response arrives one tick after Opened (the server changes state before flushing the TLS record layer; on a slow machine this is a one-tick
    // race): keep pumping until the status line is truly visible, then assert — the check is not weakened, only the same-tick race is removed.
    TEST_ASSERT(pump_until(*ingress,
                           [&] {
                               drain_tls(stream);
                               const std::string head(
                                   reinterpret_cast<const char*>(stream.data()),
                                   std::min<std::size_t>(stream.size(), 400));
                               return head.find("101") != std::string::npos;
                           },
                           5000),
                "101 seen in tls stream");
    const std::string head(reinterpret_cast<const char*>(stream.data()),
                           std::min<std::size_t>(stream.size(), 400));

    // business frame: netlink frame (PING packet) into masked binary.
    apollo::protocol::Ping ping;
    ping.timestamp = 777;
    const auto packet = apollo::protocol::MessageCodec::encode(ping, 0);
    const auto link_frame = frame_bytes(1, 0, packet);
    std::vector<std::uint8_t> ws_frame;
    append_masked_frame(ws_frame, ws::OpCode::kBinary, true, link_frame.data(),
                        link_frame.size(), 0x9a);
    {
        std::size_t off = 0;
        const auto sent = pump_until(*ingress, [&] {
            while (off < ws_frame.size()) {
                const int n = client.write(ws_frame.data() + off, ws_frame.size() - off);
                if (n <= 0) {
                    break;
                }
                off += static_cast<std::size_t>(n);
            }
            return off == ws_frame.size();
        }, 5000);
        TEST_ASSERT(sent, "ws frame sent over tls");
    }

    const auto packet_seen = pump_until(*ingress, [&] {
        drain_tls(stream);
        return observer.count(EventKind::Packet) == 1;
    }, 5000);
    TEST_ASSERT(packet_seen, "ping packet observed");
    auto events = observer.snapshot();
    TEST_ASSERT(events[1].payload == packet, "netlink payload intact over wss");

    // outbound reply: send → appends a ws binary frame to the tls stream.
    const std::vector<std::uint8_t> reply{0x01, 0x02};
    ingress->send(events[0].connectionId, reply);
    const auto replied = pump_until(*ingress, [&] {
        drain_tls(stream);
        return stream.size() >= head.size() + 2 + 6 + 2 + 4;  // 101 headers + ws frame + link frame
    }, 5000);
    TEST_ASSERT(replied, "reply received over tls");

    // outbound stream = 101 response + ws binary frame: strip headers, then decode the frame.
    const auto header_end = head.find("\r\n\r\n");
    TEST_ASSERT(header_end != std::string::npos, "101 header terminator");
    std::vector<std::uint8_t> ws_bytes(stream.begin() + static_cast<long>(header_end) + 4,
                                       stream.end());
    TEST_ASSERT(ws_bytes.size() >= 4, "ws frame bytes present");
    TEST_ASSERT(ws_bytes[0] == 0x82, "binary frame opcode");
    const std::size_t ws_len = ws_bytes[1] & 0x7F;
    TEST_ASSERT(ws_bytes.size() >= 2 + ws_len, "ws frame complete");
    netlink::FrameParser net_parser;
    const auto net_outcome = net_parser.feed(ws_bytes.data() + 2, ws_len);
    TEST_ASSERT(!net_outcome.fatal && net_outcome.frames.size() == 1, "link frame intact");
    TEST_ASSERT(net_outcome.frames[0].payload == reply, "payload intact over wss");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 8. fan-in ID ranges: TCP + WS installed together ----

bool test_fan_in_id_spaces() {
    std::cout << "Running: test_fan_in_id_spaces..." << std::endl;

    RecordingObserver observer;
    const std::uint64_t ws_base = 1 * gateway::kIngressFanInIdStride;

    // overlapping ID ranges throw on assembly.
    {
        std::vector<gateway::IngressFanInBinding> bad;
        bad.push_back(gateway::IngressFanInBinding{
            gateway::makeTcpClientIngressServer("127.0.0.1", 0, 0), 0});
        bad.push_back(gateway::IngressFanInBinding{
            gateway::makeTcpClientIngressServer("127.0.0.1", 0, 0), 0});
        bool threw = false;
        try {
            (void)gateway::makeIngressFanIn(std::move(bad));
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        TEST_ASSERT(threw, "overlapping id ranges rejected");
    }

    std::vector<gateway::IngressFanInBinding> bindings;
    bindings.push_back(gateway::IngressFanInBinding{
        gateway::makeTcpClientIngressServer("127.0.0.1", 0, 0), 0});
    gateway::WsIngressConfig ws_config;
    ws_config.host = "127.0.0.1";
    ws_config.port = 0;
    ws_config.path = "/game";
    ws_config.connectionIdBase = ws_base;
    bindings.push_back(gateway::IngressFanInBinding{
        gateway::makeWsClientIngressServer(ws_config), ws_base});
    auto fan_in = gateway::makeIngressFanIn(std::move(bindings));
    fan_in->setObserver(&observer);
    fan_in->start();
    const auto ports = fan_in->listenPorts();
    TEST_ASSERT(ports.size() == 2 && ports[0] != 0 && ports[1] != 0, "two listeners up");

    WsTestClient ws_client;
    TEST_ASSERT(ws_client.connect("127.0.0.1", ports[1]), "ws client connected");
    ws_client.sendAll(upgrade_request("GET", "/game"));

    // TCP client (bare link frames).
    int tcp_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    TEST_ASSERT(tcp_fd >= 0, "tcp socket");
    timeval tv{};
    tv.tv_sec = 10;
    ::setsockopt(tcp_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ::sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(ports[0]);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    TEST_ASSERT(::connect(tcp_fd, reinterpret_cast<::sockaddr*>(&addr), sizeof addr) == 0,
                "tcp connected");
    const std::vector<std::uint8_t> tcp_payload{0x11};
    {
        auto out = frame_bytes(1, 0, tcp_payload);
        std::size_t off = 0;
        while (off < out.size()) {
            const ssize_t n = ::send(tcp_fd, out.data() + off, out.size() - off, 0);
            if (n <= 0) break;
            off += static_cast<std::size_t>(n);
        }
    }

    TEST_ASSERT(pump_until(*fan_in, [&] {
        return observer.count(EventKind::Opened) == 2 &&
               observer.count(EventKind::Packet) == 1;
    }, 2000), "both connections admitted");
    {
        std::string response;
        TEST_ASSERT(ws_client.recvHttpResponse(response) && response.find("101") != std::string::npos,
                    "ws upgraded");
    }

    const auto events = observer.snapshot();
    ConnectionID tcp_id = 0;
    ConnectionID ws_id = 0;
    for (const auto& event : events) {
        if (event.kind == EventKind::Opened) {
            if (event.connectionId > ws_base) {
                ws_id = event.connectionId;
            } else {
                tcp_id = event.connectionId;
            }
        }
    }
    TEST_ASSERT(tcp_id == 1, "tcp id in base segment");
    TEST_ASSERT(ws_id == ws_base + 1, "ws id in ws segment");
    bool tcp_packet_seen = false;
    for (const auto& event : events) {
        if (event.kind == EventKind::Packet) {
            tcp_packet_seen = event.payload == tcp_payload && event.connectionId == tcp_id;
        }
    }
    TEST_ASSERT(tcp_packet_seen, "tcp packet via fan-in");

    // outbound routing: each reply goes back to its own listener.
    fan_in->send(tcp_id, tcp_payload);
    fan_in->send(ws_id, tcp_payload);
    pump_rounds(*fan_in, 100);
    {
        std::uint8_t chunk[256];
        const ssize_t n = ::recv(tcp_fd, chunk, sizeof chunk, 0);
        TEST_ASSERT(n > 0, "tcp reply arrived");
        netlink::FrameParser tcp_net;
        const auto outcome = tcp_net.feed(chunk, static_cast<std::size_t>(n));
        TEST_ASSERT(!outcome.fatal && outcome.frames.size() == 1 &&
                    outcome.frames[0].payload == tcp_payload,
                    "tcp reply routed to tcp listener");
    }
    {
        std::uint8_t opcode = 0;
        std::vector<std::uint8_t> payload;
        TEST_ASSERT(ws_client.recvWsFrame(opcode, payload), "ws reply arrived");
        TEST_ASSERT(opcode == static_cast<std::uint8_t>(ws::OpCode::kBinary),
                    "ws reply is binary frame");
        netlink::FrameParser ws_net;
        const auto outcome = ws_net.feed(payload);
        TEST_ASSERT(!outcome.fatal && outcome.frames.size() == 1 &&
                    outcome.frames[0].payload == tcp_payload,
                    "ws reply routed to ws listener");
    }

    // out-of-range ID tolerance (late-operation surface: no crash, no blowup).
    fan_in->send(ws_base + 500, {});
    fan_in->close(99999999999ULL, DisconnectReason::NormalClose);

    ::close(tcp_fd);
    ws_client.close();
    fan_in->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 9. WSS missing credentials → assembly throws ----

bool test_wss_without_certs_throws() {
    std::cout << "Running: test_wss_without_certs_throws..." << std::endl;

    gateway::GatewayConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.wssPort = 8443;  // not bound (the ctor does not listen); only assembly validation is exercised
    bool threw = false;
    try {
        gateway::GatewayServer server(config);
        (void)server;
    } catch (const std::runtime_error& e) {
        threw = std::string(e.what()).find("tls") != std::string::npos;
    }
    TEST_ASSERT(threw, "wss without certs rejected at assembly");

    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 10. GatewayServer full-chain e2e: PING → PONG over WS ----

// ---- 11. bounded backlog: slow-reader kick (post-upgrade outbound residue exceeds cap → SlowConsumer) ----
bool test_ws_slow_consumer_kicked() {
    std::cout << "Running: test_ws_slow_consumer_kicked..." << std::endl;

    RecordingObserver observer;
    auto ingress = make_game_ws_ingress(observer);
    TEST_ASSERT(ingress->listenPort() != 0, "ephemeral port assigned");

    WsTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");
    client.sendAll(upgrade_request("GET", "/game"));
    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Opened) == 1; },
                           2000),
                "opened after upgrade");
    std::string response;
    TEST_ASSERT(client.recvHttpResponse(response), "101 response received");

    const auto connectionId = observer.snapshot().front().connectionId;
    // client does not read: 8 MiB of business outbound data (32 x 256 KiB) far exceeds both kernel-side buffers and the
    // kMaxTxBacklogBytes=2 MiB cap — leftover flush data stays in tx; over the cap triggers a kick (same discipline as the TCP ingress;
    // the kStalledTxPumpLimit backstop for closing acknowledgements is unaffected).
    const std::vector<std::uint8_t> big(256 * 1024, 0x7C);
    for (int i = 0; i < 32; ++i) {
        ingress->send(connectionId, big);
    }
    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Closed) == 1; },
                           8000),
                "slow consumer kicked closed");
    const auto events = observer.snapshot();
    TEST_ASSERT(events.back().reason == DisconnectReason::SlowConsumer,
                "close reason is slow consumer");
    // residue does not linger in the connection table after a kick: during closing it takes the existing stalled-pump backstop (forced teardown after 500 ticks),
    // and the connection truly drops — this batch bounded backlog and the existing residue backstop form a complete closed loop. Alternate pump and client
    // large-block drains (reading only 64 B at a time never gets through the residue, so EOF is never reached).
    bool torn_down = false;
    const auto teardown_deadline = std::chrono::steady_clock::now()
                                   + std::chrono::milliseconds(5000);
    while (std::chrono::steady_clock::now() < teardown_deadline) {
        ingress->pump();
        pollfd pfd{client.fd(), POLLIN, 0};
        if (::poll(&pfd, 1, 1) > 0) {
            std::uint8_t scratch[65536];
            const ssize_t n = ::recv(client.fd(), scratch, sizeof scratch, 0);
            if (n <= 0 && !(n < 0 && errno == EINTR)) {
                torn_down = true;  // EOF or a read error (RST) both count as a disconnect received
                break;
            }
        }
    }
    TEST_ASSERT(torn_down, "closing backlog force-dropped and connection torn down");

    ingress->stop();
    client.close();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_gateway_server_ws_e2e() {
    std::cout << "Running: test_gateway_server_ws_e2e..." << std::endl;

    gateway::GatewayConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.wsPort = probe_free_port();  // port 0 means "listener disabled" at the GatewayConfig layer
    config.sessionTimeoutMs = 60000;
    config.heartbeatCheckIntervalMs = 1000;
    TEST_ASSERT(config.wsPort != 0, "free port probed");

    gateway::GatewayServer server(config);
    server.start();
    TEST_ASSERT(server.listenPort() != 0, "tcp ingress listening");
    TEST_ASSERT(server.wsListenPort() != 0, "ws ingress listening");
    TEST_ASSERT(server.wsListenPort() != server.listenPort(), "distinct listeners");

    WsTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", server.wsListenPort()), "client connected");
    client.sendAll(upgrade_request("GET", "/game"));
    std::string response;
    TEST_ASSERT(client.recvHttpResponse(response) && response.find("101") != std::string::npos,
                "upgraded");

    apollo::protocol::Ping ping;
    ping.timestamp = 12345;
    const auto packet = apollo::protocol::MessageCodec::encode(ping, 0);
    const auto link_frame = frame_bytes(1, 0, packet);
    std::vector<std::uint8_t> ws_frame;
    append_masked_frame(ws_frame, ws::OpCode::kBinary, true, link_frame.data(),
                        link_frame.size(), 0x21);
    client.sendAll(ws_frame);

    std::uint8_t opcode = 0;
    std::vector<std::uint8_t> payload;
    TEST_ASSERT(client.recvWsFrame(opcode, payload), "ws reply received");
    TEST_ASSERT(opcode == static_cast<std::uint8_t>(ws::OpCode::kBinary), "binary frame");
    netlink::FrameParser net_parser;
    const auto outcome = net_parser.feed(payload);
    TEST_ASSERT(!outcome.fatal && outcome.frames.size() == 1, "link frame intact");
    const auto& body = outcome.frames[0].payload;
    TEST_ASSERT(body.size() > sizeof(apollo::protocol::MessageHeader), "pong has header");
    apollo::protocol::MessageHeader header{};
    std::memcpy(&header, body.data(), sizeof header);
    TEST_ASSERT(header.type ==
                static_cast<std::uint16_t>(apollo::protocol::MessageType::PONG),
                "reply is PONG");
    const std::vector<std::uint8_t> pong_body(
        body.begin() + static_cast<long>(sizeof header), body.end());
    const auto pong = apollo::protocol::MessageCodec::decodeBody<apollo::protocol::Pong>(pong_body);
    TEST_ASSERT(pong.timestamp == 12345, "timestamp echoed");
    TEST_ASSERT(server.getRegisteredConnectionCount() == 1, "one session registered");

    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 12-17. WSS end-to-end ingress acceptance (L61): the same game frames/session
//      /intent paths run over the TLS record layer, with three parallel listeners (plaintext + WS + WSS coexisting); login/session admission and
//      reconnect after disconnect on WSS; clients with an untrusted chain or hostname mismatch are rejected at handshake (no session);
//      credential config negative cases throw at assembly. Protocol-update and migration-route refresh acceptance close out in the P3/P5 update and migration domains;
//      this file makes no claim of delivery. ----

// Order-independent heartbeat frame: session ID goes in the protocol header (second encode argument); the body carries only a timestamp.
std::vector<std::uint8_t> ping_packet(uint64_t session_id) {
    apollo::protocol::Ping ping;
    ping.timestamp = 24680;
    return apollo::protocol::MessageCodec::encode(ping, session_id);
}

std::vector<std::uint8_t> http_upgrade_request() {
    return upgrade_request("GET", "/game");
}

// Drain on the encrypted channel until the deadline (TLS read-side WANT_READ means "nothing yet"; same tick discipline as the test pump —
// no bare spinning, ≥2ms per tick).
bool drain_tls(tls_test_support::TlsClient& client, std::vector<std::uint8_t>& sink,
               int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::uint8_t chunk[4096];
    for (;;) {
        const int n = client.read(chunk, sizeof chunk);
        if (n > 0) {
            sink.insert(sink.end(), chunk, chunk + static_cast<std::size_t>(n));
        } else if (n < 0) {
            return false;  // EOF/error
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return true;
        }
        std::this_thread::sleep_for(kTick);
    }
}

// Write the whole buffer on the encrypted channel (TLS short writes/WANT_* absorbed by the loop).
void send_tls(tls_test_support::TlsClient& client, const std::vector<std::uint8_t>& bytes,
              int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::size_t off = 0;
    while (off < bytes.size()) {
        const int n = client.write(bytes.data() + off, bytes.size() - off);
        if (n > 0) {
            off += static_cast<std::size_t>(n);
        } else {
            if (n < 0 || std::chrono::steady_clock::now() >= deadline) {
                return;
            }
            std::this_thread::sleep_for(kTick);
        }
    }
}

// WSS test client: TLS record layer + ws frame assembly/parsing (dual to the server semantics — outbound masked,
// inbound unmasked). The fd belongs to TlsClient and is closed on destruction.
class WssTestClient {
public:
    ~WssTestClient() { close(); }

    bool connect(std::uint16_t port) {
        std::string error;
        if (!tls_.start("127.0.0.1", port, error)) {
            return false;
        }
        return true;
    }

    bool handshake(int timeout_ms = 5000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            const auto step = tls_.step();
            if (step == tls_test_support::TlsClient::Step::kConnected) {
                up_ = true;
                return true;
            }
            if (step == tls_test_support::TlsClient::Step::kFailed ||
                std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(kTick);
        }
    }

    bool tlsUp() const { return up_; }
    std::uint32_t verifyResult() const { return tls_.verifyResult(); }
    std::string tlsError() const { return tls_.lastError(); }
    // verification config (must precede connect — SSL_new copies the ctx verify mode).
    bool configureVerify(const std::string& ca_pem_path, const std::string& host) {
        return tls_.configureVerify(ca_pem_path, host);
    }

    void sendAll(const std::vector<std::uint8_t>& bytes) { send_tls(tls_, bytes, 5000); }

    bool drain(std::vector<std::uint8_t>& sink) { return drain_tls(tls_, sink, 10); }

    // Read HTTP response headers (up to \r\n\r\n).
    bool recvHttpResponse(std::string& response, int timeout_ms = 5000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            const auto found = std::search(buf_.begin(), buf_.end(), kHeaderTerm,
                                           kHeaderTerm + 4);
            if (found != buf_.end()) {
                response.assign(buf_.begin(), found + 4);
                buf_.erase(buf_.begin(), found + 4);
                return true;
            }
            if (std::chrono::steady_clock::now() >= deadline || !drain(buf_)) {
                return false;
            }
        }
    }

    // Read one server frame (unmasked).
    bool recvWsFrame(std::uint8_t& opcode, std::vector<std::uint8_t>& payload,
                     int timeout_ms = 5000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            if (buf_.size() >= 2) {
                const std::uint8_t b0 = buf_[0];
                const std::uint8_t b1 = buf_[1];
                if ((b1 & 0x80) != 0) {
                    return false;  // server frames are unmasked — a set mask bit is invalid
                }
                const std::uint8_t len7 = static_cast<std::uint8_t>(b1 & 0x7F);
                std::size_t header = 2;
                std::size_t len = len7;
                if (len7 == 126) {
                    if (buf_.size() < 4) {
                        header = 4;
                        len = 0xFFFF;  // placeholder: read more if insufficient
                    } else {
                        len = (static_cast<std::size_t>(buf_[2]) << 8) | buf_[3];
                        header = 4;
                    }
                } else if (len7 == 127) {
                    if (buf_.size() < 10) {
                        header = 10;
                        len = 0xFFFFFFFFFFFFFFFFull;
                    } else {
                        len = 0;
                        for (int i = 0; i < 8; ++i) {
                            len = (len << 8) | buf_[2 + i];
                        }
                        header = 10;
                    }
                }
                if (buf_.size() >= header + len) {
                    opcode = static_cast<std::uint8_t>(b0 & 0x0F);
                    payload.assign(buf_.begin() + static_cast<long>(header),
                                   buf_.begin() + static_cast<long>(header + len));
                    buf_.erase(buf_.begin(), buf_.begin() + static_cast<long>(header + len));
                    return true;
                }
            }
            if (std::chrono::steady_clock::now() >= deadline || !drain(buf_)) {
                return false;
            }
        }
    }

    void close() {
        buf_.clear();
        up_ = false;
        tls_.close();
    }

private:
    tls_test_support::TlsClient tls_;
    bool up_ = false;
    std::vector<std::uint8_t> buf_;
};

bool wait_until(const std::function<bool()>& pred, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(kTick);
    }
    return pred();
}

// Plaintext TCP comparison client (cross-transport recovery surface: a WSS session resumed via the TCP ingress).
class TcpTestClient {
public:
    ~TcpTestClient() { close(); }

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

    // Read one link frame, return its payload (full protocol frame).
    bool recvLinkFrame(std::vector<std::uint8_t>& payload) {
        for (;;) {
            if (!pending_.empty()) {
                payload = std::move(pending_.front());
                pending_.pop_front();
                return true;
            }
            if (!fill()) {
                return false;
            }
            const auto outcome = parser_.feed(buf_.data(), buf_.size());
            if (outcome.fatal) {
                return false;
            }
            buf_.clear();
            for (auto& frame : outcome.frames) {
                pending_.push_back(std::move(frame.payload));
            }
        }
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
    netlink::FrameParser parser_;
    std::deque<std::vector<std::uint8_t>> pending_;
};

bool test_gateway_wss_game_e2e() {
    std::cout << "Running: test_gateway_wss_game_e2e..." << std::endl;

    const std::string dir = "/tmp/apollo-ws-ingress-tests-" + std::to_string(::getpid());
    TEST_ASSERT(::system(("mkdir -p " + dir).c_str()) == 0, "cert dir created");
    const auto certs = tls_test_support::generate_self_signed(dir, "accept", "localhost");
    TEST_ASSERT(certs.error.empty(), "self-signed cert generated");

    apollo::net::tls::TlsServerContext tls_context;
    TEST_ASSERT(tls_context.load(certs.cert_path, certs.key_path).ok, "tls context loaded");

    // three parallel listeners: TCP plaintext primary ingress + WS + WSS (disjoint ID partitions, plaintext/TLS coexisting).
    gateway::GatewayConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.wsPort = probe_free_port();
    config.wssPort = probe_free_port();
    config.tlsCertPath = certs.cert_path;
    config.tlsKeyPath = certs.key_path;
    config.sessionTimeoutMs = 60000;
    config.heartbeatCheckIntervalMs = 1000;
    TEST_ASSERT(config.wsPort != 0 && config.wssPort != 0, "free ports probed");

    gateway::GatewayServer server(config);
    server.start();
    TEST_ASSERT(server.listenPort() != 0, "tcp ingress listening");
    TEST_ASSERT(server.wsListenPort() != 0, "ws ingress listening");
    TEST_ASSERT(server.wssListenPort() != 0, "wss ingress listening");
    TEST_ASSERT(server.wssListenPort() != server.wsListenPort() &&
                    server.wssListenPort() != server.listenPort() &&
                    server.wsListenPort() != server.listenPort(),
                "three distinct listeners coexist");

    WssTestClient client;
    // verification enabled: trust anchor = the server certificate itself (self-signed, also CA) + hostname localhost.
    // must precede connect — SSL_new copies the ctx verify mode.
    TEST_ASSERT(client.configureVerify(certs.cert_path, "localhost"), "verify configured");
    TEST_ASSERT(client.connect(server.wssListenPort()), "tcp connect to wss listener");
    TEST_ASSERT(client.handshake(), "tls handshake accepted (chain + host verified)");
    TEST_ASSERT(client.verifyResult() == 0, "verification result clean");

    client.sendAll(http_upgrade_request());
    std::string response;
    TEST_ASSERT(client.recvHttpResponse(response) &&
                    response.find("101") != std::string::npos,
                "upgraded over tls");

    const auto packet = ping_packet(0);
    const auto link_frame = frame_bytes(1, 0, packet);
    std::vector<std::uint8_t> ws_frame;
    append_masked_frame(ws_frame, ws::OpCode::kBinary, true, link_frame.data(),
                        link_frame.size(), 0x5b);
    client.sendAll(ws_frame);

    std::uint8_t opcode = 0;
    std::vector<std::uint8_t> payload;
    TEST_ASSERT(client.recvWsFrame(opcode, payload), "pong received over tls");
    TEST_ASSERT(opcode == static_cast<std::uint8_t>(ws::OpCode::kBinary), "binary frame over tls");
    netlink::FrameParser net_parser;
    const auto outcome = net_parser.feed(payload);
    TEST_ASSERT(!outcome.fatal && outcome.frames.size() == 1, "link frame intact over tls");
    const auto& body = outcome.frames[0].payload;
    TEST_ASSERT(body.size() > sizeof(apollo::protocol::MessageHeader), "pong carries header");
    apollo::protocol::MessageHeader header{};
    std::memcpy(&header, body.data(), sizeof header);
    TEST_ASSERT(header.type == static_cast<std::uint16_t>(apollo::protocol::MessageType::PONG),
                "reply is PONG over tls");
    const std::vector<std::uint8_t> pong_body(
        body.begin() + static_cast<long>(sizeof header), body.end());
    const auto pong = apollo::protocol::MessageCodec::decodeBody<apollo::protocol::Pong>(pong_body);
    TEST_ASSERT(pong.timestamp == 24680, "timestamp echoed over tls");
    TEST_ASSERT(server.getRegisteredConnectionCount() == 1, "wss session registered");

    client.close();
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_gateway_wss_resume_after_drop() {
    std::cout << "Running: test_gateway_wss_resume_after_drop..." << std::endl;

    const std::string dir = "/tmp/apollo-ws-ingress-tests-" + std::to_string(::getpid());
    const auto certs = tls_test_support::generate_self_signed(dir, "accept", "localhost");
    TEST_ASSERT(certs.error.empty(), "self-signed cert generated");
    apollo::net::tls::TlsServerContext tls_context;
    TEST_ASSERT(tls_context.load(certs.cert_path, certs.key_path).ok, "tls context loaded");

    // 20s retention window (reconnect immediately after disconnect, recover within the window); heartbeat timeout does not interfere.
    gateway::GatewayConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.wssPort = probe_free_port();
    config.tlsCertPath = certs.cert_path;
    config.tlsKeyPath = certs.key_path;
    config.sessionRetentionMs = 20000;
    config.sessionTimeoutMs = 600000;
    config.heartbeatCheckIntervalMs = 50;
    config.controlM1Port = 0;
    TEST_ASSERT(config.wssPort != 0, "free port probed");
    gateway::GatewayServer server(config);
    server.start();
    TEST_ASSERT(server.wssListenPort() != 0, "wss ingress listening");

    WssTestClient first;
    TEST_ASSERT(first.configureVerify(certs.cert_path, "localhost"), "verify configured");
    TEST_ASSERT(first.connect(server.wssListenPort()), "first wss connected");
    TEST_ASSERT(first.handshake(), "first tls handshake accepted");
    first.sendAll(http_upgrade_request());
    std::string response;
    TEST_ASSERT(first.recvHttpResponse(response) && response.find("101") != std::string::npos,
                "first upgraded");
    const auto ping_frame = frame_bytes(1, 0, ping_packet(0));
    std::vector<std::uint8_t> first_ws_frame;
    append_masked_frame(first_ws_frame, ws::OpCode::kBinary, true, ping_frame.data(),
                        ping_frame.size(), 0x31);
    first.sendAll(first_ws_frame);
    std::uint8_t opcode = 0;
    std::vector<std::uint8_t> payload;
    TEST_ASSERT(first.recvWsFrame(opcode, payload), "first pong received");
    netlink::FrameParser first_parser;
    const auto first_outcome = first_parser.feed(payload);
    TEST_ASSERT(!first_outcome.fatal && first_outcome.frames.size() == 1, "link frame intact");
    const auto session_header = apollo::protocol::MessageCodec::parseHeader(
        first_outcome.frames[0].payload.data(), first_outcome.frames[0].payload.size());
    const auto old_session_id = session_header.sessionId;
    TEST_ASSERT(server.authenticateSession(old_session_id, 910007, "ticket"),
                "player bound on wss session");

    first.close();
    const auto torn_down = wait_until([&] { return server.getRegisteredConnectionCount() == 0; },
                                      3000);
    TEST_ASSERT(torn_down, "first wss connection torn down");
    TEST_ASSERT(server.getSessionCount() == 1, "session retained for resume");

    // reconnect: fresh TLS connection → upgrade → frame header carries the old session ID = recovery attempt (continue with the same ID).
    WssTestClient second;
    TEST_ASSERT(second.configureVerify(certs.cert_path, "localhost"), "verify configured");
    TEST_ASSERT(second.connect(server.wssListenPort()), "second wss connected");
    TEST_ASSERT(second.handshake(), "second tls handshake accepted");
    second.sendAll(http_upgrade_request());
    std::string second_response;
    TEST_ASSERT(second.recvHttpResponse(second_response) &&
                    second_response.find("101") != std::string::npos,
                "second upgraded");
    const auto resume_frame = frame_bytes(1, 0, ping_packet(old_session_id));
    std::vector<std::uint8_t> second_ws;
    append_masked_frame(second_ws, ws::OpCode::kBinary, true, resume_frame.data(),
                        resume_frame.size(), 0x77);
    second.sendAll(second_ws);

    std::vector<std::uint8_t> second_payload;
    TEST_ASSERT(second.recvWsFrame(opcode, second_payload), "resumed pong received");
    netlink::FrameParser second_parser;
    const auto second_outcome = second_parser.feed(second_payload);
    TEST_ASSERT(!second_outcome.fatal && second_outcome.frames.size() == 1,
                "resumed link frame intact");
    const auto resumed_header = apollo::protocol::MessageCodec::parseHeader(
        second_outcome.frames[0].payload.data(), second_outcome.frames[0].payload.size());
    TEST_ASSERT(resumed_header.sessionId == old_session_id, "resumed same session over wss");
    TEST_ASSERT(server.getRegisteredConnectionCount() == 1, "one connection after resume");
    TEST_ASSERT(server.getSessionCount() == 1, "one session after resume");

    second.close();
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_gateway_wss_resume_after_tcp_drop() {
    std::cout << "Running: test_gateway_wss_resume_after_tcp_drop..." << std::endl;

    const std::string dir = "/tmp/apollo-ws-ingress-tests-" + std::to_string(::getpid());
    const auto certs = tls_test_support::generate_self_signed(dir, "accept", "localhost");
    TEST_ASSERT(certs.error.empty(), "self-signed cert generated");
    apollo::net::tls::TlsServerContext tls_context;
    TEST_ASSERT(tls_context.load(certs.cert_path, certs.key_path).ok, "tls context loaded");

    // WSS session drops → client switches to the TCP plaintext ingress to recover: sessions are not bound to a transport.
    gateway::GatewayConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.wssPort = probe_free_port();
    config.tlsCertPath = certs.cert_path;
    config.tlsKeyPath = certs.key_path;
    config.sessionRetentionMs = 20000;
    config.sessionTimeoutMs = 600000;
    config.heartbeatCheckIntervalMs = 50;
    config.controlM1Port = 0;
    gateway::GatewayServer server(config);
    server.start();

    WssTestClient first;
    TEST_ASSERT(first.configureVerify(certs.cert_path, "localhost"), "verify configured");
    TEST_ASSERT(first.connect(server.wssListenPort()), "wss connected");
    TEST_ASSERT(first.handshake(), "tls handshake accepted");
    first.sendAll(http_upgrade_request());
    std::string response;
    TEST_ASSERT(first.recvHttpResponse(response) && response.find("101") != std::string::npos,
                "upgraded");
    const auto ping_frame = frame_bytes(1, 0, ping_packet(0));
    std::vector<std::uint8_t> first_ws_frame;
    append_masked_frame(first_ws_frame, ws::OpCode::kBinary, true, ping_frame.data(),
                        ping_frame.size(), 0x31);
    first.sendAll(first_ws_frame);
    std::uint8_t opcode = 0;
    std::vector<std::uint8_t> payload;
    TEST_ASSERT(first.recvWsFrame(opcode, payload), "pong received over wss");
    netlink::FrameParser first_parser;
    const auto first_outcome = first_parser.feed(payload);
    TEST_ASSERT(!first_outcome.fatal && first_outcome.frames.size() == 1, "link frame intact");
    const auto old_session_id = apollo::protocol::MessageCodec::parseHeader(
                                    first_outcome.frames[0].payload.data(),
                                    first_outcome.frames[0].payload.size())
                                    .sessionId;
    TEST_ASSERT(server.authenticateSession(old_session_id, 910008, "ticket"),
                "player bound on wss session");

    first.close();
    TEST_ASSERT(wait_until([&] { return server.getRegisteredConnectionCount() == 0; }, 3000),
                "wss connection torn down");
    TEST_ASSERT(server.getSessionCount() == 1, "session retained");

    TcpTestClient tcp;
    TEST_ASSERT(tcp.connect("127.0.0.1", server.listenPort()), "tcp connected");
    tcp.sendAll(frame_bytes(1, 0, ping_packet(old_session_id)));
    std::vector<std::uint8_t> tcp_reply;
    TEST_ASSERT(tcp.recvLinkFrame(tcp_reply), "pong received over tcp");
    const auto resumed_header =
        apollo::protocol::MessageCodec::parseHeader(tcp_reply.data(), tcp_reply.size());
    TEST_ASSERT(resumed_header.sessionId == old_session_id,
                "resumed same session across wss -> tcp");
    TEST_ASSERT(server.getSessionCount() == 1, "one session across transports");

    tcp.close();
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_gateway_wss_rejects_untrusted_chain() {
    std::cout << "Running: test_gateway_wss_rejects_untrusted_chain..." << std::endl;

    const std::string dir = "/tmp/apollo-ws-ingress-tests-" + std::to_string(::getpid());
    const auto certs = tls_test_support::generate_self_signed(dir, "accept", "localhost");
    const auto other = tls_test_support::generate_self_signed(dir, "other", "localhost");
    TEST_ASSERT(certs.error.empty() && other.error.empty(), "two cert fixtures generated");
    apollo::net::tls::TlsServerContext tls_context;
    TEST_ASSERT(tls_context.load(certs.cert_path, certs.key_path).ok, "tls context loaded");

    gateway::GatewayConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.wssPort = probe_free_port();
    config.tlsCertPath = certs.cert_path;
    config.tlsKeyPath = certs.key_path;
    gateway::GatewayServer server(config);
    server.start();
    TEST_ASSERT(server.wssListenPort() != 0, "wss ingress listening");

    // trust anchor = an unrelated self-signed certificate: the server chain is untrusted → fatal handshake.
    tls_test_support::TlsClient client;
    TEST_ASSERT(client.configureVerify(other.cert_path, "localhost"), "untrusted anchor bound");
    std::string error;
    TEST_ASSERT(client.start("127.0.0.1", server.wssListenPort(), error), "tcp connect ok");

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
    tls_test_support::TlsClient::Step step = tls_test_support::TlsClient::Step::kInProgress;
    while (std::chrono::steady_clock::now() < deadline) {
        step = client.step();
        if (step != tls_test_support::TlsClient::Step::kInProgress) {
            break;
        }
        std::this_thread::sleep_for(kTick);
    }
    TEST_ASSERT(step == tls_test_support::TlsClient::Step::kFailed,
                "untrusted chain fails the handshake");
    TEST_ASSERT(client.verifyResult() == X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT,
                "verify code = untrusted self-signed chain");
    TEST_ASSERT(!client.lastError().empty(), "failure reason readable");

    // ingress side: connections that fail the handshake never reach the game session surface (no registration, no session).
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    TEST_ASSERT(server.getRegisteredConnectionCount() == 0, "no connection registered");
    TEST_ASSERT(server.getSessionCount() == 0, "no session created");

    client.close();
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_gateway_wss_rejects_hostname_mismatch() {
    std::cout << "Running: test_gateway_wss_rejects_hostname_mismatch..." << std::endl;

    const std::string dir = "/tmp/apollo-ws-ingress-tests-" + std::to_string(::getpid());
    const auto certs = tls_test_support::generate_self_signed(dir, "accept", "localhost");
    TEST_ASSERT(certs.error.empty(), "self-signed cert generated");
    apollo::net::tls::TlsServerContext tls_context;
    TEST_ASSERT(tls_context.load(certs.cert_path, certs.key_path).ok, "tls context loaded");

    gateway::GatewayConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.wssPort = probe_free_port();
    config.tlsCertPath = certs.cert_path;
    config.tlsKeyPath = certs.key_path;
    gateway::GatewayServer server(config);
    server.start();

    // chain trusted (anchor = server certificate) but hostname does not match the certificate subject → fatal handshake.
    tls_test_support::TlsClient client;
    TEST_ASSERT(client.configureVerify(certs.cert_path, "other.example"),
                "chain trusted, host bound to mismatch");
    std::string error;
    TEST_ASSERT(client.start("127.0.0.1", server.wssListenPort(), error), "tcp connect ok");

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
    tls_test_support::TlsClient::Step step = tls_test_support::TlsClient::Step::kInProgress;
    while (std::chrono::steady_clock::now() < deadline) {
        step = client.step();
        if (step != tls_test_support::TlsClient::Step::kInProgress) {
            break;
        }
        std::this_thread::sleep_for(kTick);
    }
    TEST_ASSERT(step == tls_test_support::TlsClient::Step::kFailed,
                "hostname mismatch fails the handshake");
    TEST_ASSERT(client.verifyResult() == X509_V_ERR_HOSTNAME_MISMATCH,
                "verify code = hostname mismatch");
    TEST_ASSERT(!client.lastError().empty(), "failure reason readable");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    TEST_ASSERT(server.getRegisteredConnectionCount() == 0, "no connection registered");

    client.close();
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_gateway_wss_key_config_rejected() {
    std::cout << "Running: test_gateway_wss_key_config_rejected..." << std::endl;

    const std::string dir = "/tmp/apollo-ws-ingress-tests-" + std::to_string(::getpid());
    TEST_ASSERT(::system(("mkdir -p " + dir).c_str()) == 0, "cert dir created");

    // 1) credential file missing → assembly throws with a readable reason.
    {
        gateway::GatewayConfig config;
        config.wssPort = probe_free_port();
        config.tlsCertPath = dir + "/missing.crt.pem";
        config.tlsKeyPath = dir + "/missing.key.pem";
        bool threw = false;
        std::string message;
        try {
            gateway::GatewayServer server(config);
            (void)server;
        } catch (const std::exception& ex) {
            threw = true;
            message = ex.what();
        }
        TEST_ASSERT(threw, "missing cert/key rejected at assembly");
        TEST_ASSERT(message.find("tls") != std::string::npos,
                    "assembly error names tls: " + message);
    }

    // 2) valid certificate + missing private key file → load failure surface is readable (not a transport error).
    const auto certs = tls_test_support::generate_self_signed(dir, "accept", "localhost");
    TEST_ASSERT(certs.error.empty(), "self-signed cert generated");
    {
        gateway::GatewayConfig config;
        config.wssPort = probe_free_port();
        config.tlsCertPath = certs.cert_path;
        config.tlsKeyPath = dir + "/nope.key.pem";
        bool threw = false;
        std::string message;
        try {
            gateway::GatewayServer server(config);
            (void)server;
        } catch (const std::exception& ex) {
            threw = true;
            message = ex.what();
        }
        TEST_ASSERT(threw, "missing private key rejected at assembly");
        TEST_ASSERT(message.find("wss tls context load failed") != std::string::npos,
                    "load failure surfaced: " + message);
    }

    // 3) private key file content is not PEM → readable load failure reason (no silent downgrade to a plaintext ingress).
    const std::string garbage_key = dir + "/garbage.key.pem";
    {
        std::FILE* key = std::fopen(garbage_key.c_str(), "wb");
        TEST_ASSERT(key != nullptr, "garbage key file opened");
        const char text[] = "not a private key at all\n";
        std::fwrite(text, 1, sizeof(text), key);
        std::fclose(key);
    }
    {
        gateway::GatewayConfig config;
        config.wssPort = probe_free_port();
        config.tlsCertPath = certs.cert_path;
        config.tlsKeyPath = garbage_key;
        bool threw = false;
        std::string message;
        try {
            gateway::GatewayServer server(config);
            (void)server;
        } catch (const std::exception& ex) {
            threw = true;
            message = ex.what();
        }
        TEST_ASSERT(threw, "garbage private key rejected at assembly");
        TEST_ASSERT(!message.empty(), "load failure reason readable");
    }

    std::cout << "  PASSED" << std::endl;
    return true;
}

#endif // !_WIN32

}  // namespace

int main() {
#if !defined(_WIN32)
    const struct {
        const char* name;
        bool (*fn)();
    } cases[] = {
        {"ws_upgrade_roundtrip", test_ws_upgrade_roundtrip},
        {"ws_wrong_path_rejected", test_ws_wrong_path_rejected},
        {"ws_invalid_upgrade_rejected", test_ws_invalid_upgrade_rejected},
        {"ws_garbage_rejected", test_ws_garbage_rejected},
        {"ws_ping_close_control", test_ws_ping_close_control},
        {"ws_text_frame_rejected", test_ws_text_frame_rejected},
        {"wss_roundtrip", test_wss_roundtrip},
        {"fan_in_id_spaces", test_fan_in_id_spaces},
        {"wss_without_certs_throws", test_wss_without_certs_throws},
        {"gateway_server_ws_e2e", test_gateway_server_ws_e2e},
        {"ws_slow_consumer_kicked", test_ws_slow_consumer_kicked},
        {"gateway_wss_game_e2e", test_gateway_wss_game_e2e},
        {"gateway_wss_resume_after_drop", test_gateway_wss_resume_after_drop},
        {"gateway_wss_resume_after_tcp_drop", test_gateway_wss_resume_after_tcp_drop},
        {"gateway_wss_rejects_untrusted_chain", test_gateway_wss_rejects_untrusted_chain},
        {"gateway_wss_rejects_hostname_mismatch", test_gateway_wss_rejects_hostname_mismatch},
        {"gateway_wss_key_config_rejected", test_gateway_wss_key_config_rejected},
    };

    int failed = 0;
    for (const auto& case_entry : cases) {
        if (!case_entry.fn()) {
            std::cerr << "FAIL: case " << case_entry.name << std::endl;
            ++failed;
        }
    }
    if (failed == 0) {
        std::cout << "All tests passed" << std::endl;
        return 0;
    }
    std::cerr << failed << " test(s) failed" << std::endl;
    return 1;
#else
    std::cout << "skipped: link TCP/TLS transports are POSIX-only in this batch" << std::endl;
    return 0;
#endif
}
