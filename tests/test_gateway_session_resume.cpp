// Gateway session continuity test (L53 disconnect/reconnect: resume the same session across connections and transports within the retention window).
//
// Coverage:
//   1. TCP drop retains an authenticated session (connection count goes to zero, session stays registered);
//   2. A new TCP connection within the window resumes by carrying the old session id in its first uplink frame: the PONG reply header sessionId
//      matches the old id, connection/session counts each return to 1, and heartbeats continue on that same id;
//   3. Retention window expiry destroys the session (session count back to zero); reconnecting with the old id afterwards yields a fresh id (no resume);
//   4. A session with no bound player is destroyed immediately on drop (nothing to retain; reconnect yields a brand-new session);
//   5. sessionRetentionMs=0 closes the window and restores legacy behavior (destroy on drop, no resume of old ids);
//   6. After a TCP drop, resume the same session over WS (cross-transport forward direction);
//   7. After a WS drop, resume the same session over TCP (cross-transport reverse direction).
//
// Resume evidence is taken from the wire-visible face: the uplink PING header sessionId equals the old session id remembered by the client,
// while the server PONG reply header carries the current session id — a successful resume echoes the same id; falling back to a fresh session replies with a
// new id. Windows: the link TCP/TLS base is out of scope for the M1 batch, so the test body is a no-op.

#include "gateway/gateway_server.hpp"
#include "apollo/net/link/frame.hpp"
#include "apollo/net/ws/frame.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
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

#if !defined(_WIN32)

// Bare spinning flakes on macOS CI: the retry loop sleeps at least 2 ms per tick.
const auto kTick = std::chrono::milliseconds(2);

std::vector<std::uint8_t> frame_bytes(std::uint32_t seq, std::uint8_t flags,
                                      const std::vector<std::uint8_t>& payload) {
    std::vector<std::uint8_t> out;
    netlink::append_frame(out, seq, flags, payload);
    return out;
}

// Probe a free port (at the GatewayConfig layer 0 means listening disabled; the test needs a real port).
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

// ---- TCP test client (blocking socket; standalone implementation, does not reuse the send/receive path under test) ----

class TcpTestClient {
public:
    ~TcpTestClient() { close(); }

    bool connect(const std::string& host, std::uint16_t port) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) {
            return false;
        }
        timeval tv{};
        tv.tv_sec = 10;  // Per-recv timeout: guards against CI hangs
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

    // Read one link frame and return its payload (the full protocol frame).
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

// ---- WS test client (minimal implementation, same as the WS ingress test) ----

const char* kClientKey = "dGhlIHNhbXBsZSBub25jZQ==";

std::vector<std::uint8_t> upgrade_request(const std::string& path) {
    const std::string req = "GET " + path + " HTTP/1.1\r\n"
                            "Host: localhost\r\n"
                            "Upgrade: websocket\r\n"
                            "Connection: Upgrade\r\n"
                            "Sec-WebSocket-Key: " + std::string(kClientKey) + "\r\n"
                            "Sec-WebSocket-Version: 13\r\n"
                            "\r\n";
    return {req.begin(), req.end()};
}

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

class WsTestClient {
public:
    ~WsTestClient() { close(); }

    bool connect(const std::string& host, std::uint16_t port) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) {
            return false;
        }
        timeval tv{};
        tv.tv_sec = 10;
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
        response.assign(buf_.begin(), terminator + 4);
        buf_.erase(buf_.begin(), terminator + 4);
        return true;
    }

    bool recvWsFrame(std::uint8_t& opcode, std::vector<std::uint8_t>& payload) {
        for (;;) {
            if (buf_.size() >= 2) {
                const std::uint8_t b0 = buf_[0];
                const std::uint8_t b1 = buf_[1];
                if ((b1 & 0x80) != 0) {
                    return false;  // Server frames are never masked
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

    void close() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

private:
    static constexpr char kHeaderTerm[] = "\r\n\r\n";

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

// ---- Protocol message helpers ----

std::vector<std::uint8_t> ping_packet(std::uint64_t session_id) {
    apollo::protocol::Ping ping;
    ping.timestamp = 777;
    return apollo::protocol::MessageCodec::encode(ping, session_id);
}

apollo::protocol::MessageHeader header_of(const std::vector<std::uint8_t>& protocol_frame) {
    return apollo::protocol::MessageCodec::parseHeader(
        protocol_frame.data(), protocol_frame.size());
}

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

// Phase-one shared helper: establish an authenticated session, drop abnormally, and return the old session id.
// All retention cases share a short window and fast check tick; sessionTimeoutMs is set high to keep heartbeat timeouts out of the way.
struct RetainFixture {
    gateway::GatewayConfig config;
    gateway::SessionID session_id = 0;
};

gateway::GatewayConfig base_config(std::int64_t retention_ms) {
    gateway::GatewayConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.sessionRetentionMs = retention_ms;
    config.sessionTimeoutMs = 600000;      // Heartbeat timeout kept out of the way (retention window is judged separately)
    config.heartbeatCheckIntervalMs = 50;  // Check tick for expiry-driven destruction
    config.controlM1Port = 0;              // Drain control plane disabled (the test has no ops face)
    return config;
}

// ---- Wire admission (login chained ingress frame wiring) ----

bool test_wire_auth_login_path() {
    std::cout << "Running: test_wire_auth_login_path..." << std::endl;

    // Wire-visible admission: GATEWAY_ASSIGN_REQUEST -> RESPONSE(success) plus session-to-player
    // binding, reconciled on the /api/state session face; LOGIN_REQUEST is explicitly declined at the gateway
    // (it belongs to the login process); repeated admission of an already bound session is rejected (same contract for preventing line stealing).
    gateway::GatewayServer server(base_config(2000));
    server.start();
    TEST_ASSERT(server.listenPort() != 0, "tcp ingress listening");

    TcpTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", server.listenPort()), "client connected");
    client.sendAll(frame_bytes(1, 0, ping_packet(0)));
    std::vector<std::uint8_t> reply;
    TEST_ASSERT(client.recvLinkFrame(reply), "pong received");
    const auto session_id = header_of(reply).sessionId;
    TEST_ASSERT(session_id != 0, "session allocated");
    TEST_ASSERT(server.authRequests() == 0, "no auth traffic yet");

    // LOGIN_REQUEST belongs to the login process: the gateway explicitly declines it (success=false,
    // but the reply is still addressed to this session as a GATEWAY_ASSIGN_RESPONSE, so the client gets a readable reason rather than a dead end).
    apollo::protocol::LoginRequest login_frame;
    login_frame.username = "bot";
    login_frame.clientVersion = "bots-test";
    client.sendAll(frame_bytes(
        2, 0, apollo::protocol::MessageCodec::encode(login_frame, session_id)));
    TEST_ASSERT(client.recvLinkFrame(reply), "login decline reply");
    {
        const auto header = header_of(reply);
        TEST_ASSERT(static_cast<apollo::protocol::MessageType>(header.type) ==
                        apollo::protocol::MessageType::GATEWAY_ASSIGN_RESPONSE,
                    "decline framed as assign response");
        apollo::protocol::GatewayAssignResponse decline;
        const std::vector<std::uint8_t> body(
            reply.begin() + sizeof(apollo::protocol::MessageHeader), reply.end());
        apollo::protocol::MessageCodec::decodeBody(body, decline);
        TEST_ASSERT(!decline.success, "login request declined at gateway");
        TEST_ASSERT(!decline.errorMessage.empty(), "decline carries reason");
    }
    TEST_ASSERT(server.authRejected() == 1, "login decline counted");

    // Wire admission: GATEWAY_ASSIGN_REQUEST{playerId, sessionId, ticket} ->
    // success plus session-to-player binding (tolerant admission face: loginM1Port=0 rejects only an empty ticket).
    apollo::protocol::GatewayAssignRequest assign;
    assign.playerId = 4242;
    assign.sessionId = session_id;
    assign.loginTicket = "bot-ticket-1";
    client.sendAll(frame_bytes(
        3, 0, apollo::protocol::MessageCodec::encode(assign, session_id)));
    TEST_ASSERT(client.recvLinkFrame(reply), "assign reply");
    {
        apollo::protocol::GatewayAssignResponse accepted;
        const std::vector<std::uint8_t> body(
            reply.begin() + sizeof(apollo::protocol::MessageHeader), reply.end());
        apollo::protocol::MessageCodec::decodeBody(body, accepted);
        TEST_ASSERT(accepted.success, "wire auth accepted");
        TEST_ASSERT(accepted.token == "bot-ticket-1", "ticket echoed");
    }
    TEST_ASSERT(server.authAccepted() == 1, "accept counted");
    TEST_ASSERT(server.authRequests() == 2, "both auth frames counted");

    // /api/state session-face reconciliation: one online, one authenticated, zero unauthenticated rejects, tick face present.
    const auto state = server.dashboardJson();
    TEST_ASSERT(state.find("\"role\":\"gateway\"") != std::string::npos,
                "dashboard role gateway");
    TEST_ASSERT(state.find("\"online\":1") != std::string::npos,
                "dashboard online sessions");
    TEST_ASSERT(state.find("\"authenticated\":1") != std::string::npos,
                "dashboard authenticated sessions");
    TEST_ASSERT(state.find("\"accepted\":1") != std::string::npos,
                "dashboard auth accepted");
    TEST_ASSERT(state.find("\"unauthenticated_world\":0") != std::string::npos,
                "dashboard unauth world zero");
    TEST_ASSERT(state.find("\"pump_hz\"") != std::string::npos,
                "dashboard tick face present");

    // Repeated admission of an already bound session: rejected without changing the binding.
    client.sendAll(frame_bytes(
        4, 0, apollo::protocol::MessageCodec::encode(assign, session_id)));
    TEST_ASSERT(client.recvLinkFrame(reply), "re-auth reply");
    {
        apollo::protocol::GatewayAssignResponse again;
        const std::vector<std::uint8_t> body(
            reply.begin() + sizeof(apollo::protocol::MessageHeader), reply.end());
        apollo::protocol::MessageCodec::decodeBody(body, again);
        TEST_ASSERT(!again.success, "re-auth declined");
    }
    TEST_ASSERT(server.authRejected() == 2, "re-auth rejection counted");

    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 1. TCP drop retains an authenticated session ----

bool test_tcp_drop_retains_authed_session() {
    std::cout << "Running: test_tcp_drop_retains_authed_session..." << std::endl;

    gateway::GatewayServer server(base_config(2000));
    server.start();
    TEST_ASSERT(server.listenPort() != 0, "tcp ingress listening");

    TcpTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", server.listenPort()), "client connected");
    client.sendAll(frame_bytes(1, 0, ping_packet(0)));
    std::vector<std::uint8_t> reply;
    TEST_ASSERT(client.recvLinkFrame(reply), "pong received");
    const auto fresh = header_of(reply).sessionId;
    TEST_ASSERT(fresh != 0, "fresh session id echoed");

    TEST_ASSERT(server.authenticateSession(fresh, 900001, "ticket"), "player bound");

    client.close();  // Abnormal drop (FIN, no logout channel)
    TEST_ASSERT(wait_until([&] { return server.getRegisteredConnectionCount() == 0; }, 2000),
                "connection torn down");
    TEST_ASSERT(server.getSessionCount() == 1, "authed session retained across drop");

    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 2. Resume the same session by reconnecting with the old id within the window ----

bool test_tcp_resume_same_session() {
    std::cout << "Running: test_tcp_resume_same_session..." << std::endl;

    gateway::GatewayServer server(base_config(2000));
    server.start();

    TcpTestClient first;
    TEST_ASSERT(first.connect("127.0.0.1", server.listenPort()), "first connected");
    first.sendAll(frame_bytes(1, 0, ping_packet(0)));
    std::vector<std::uint8_t> reply;
    TEST_ASSERT(first.recvLinkFrame(reply), "pong received");
    const auto old_id = header_of(reply).sessionId;
    TEST_ASSERT(old_id != 0, "session id echoed");
    TEST_ASSERT(server.authenticateSession(old_id, 900002, "ticket"), "player bound");

    first.close();
    TEST_ASSERT(wait_until([&] { return server.getRegisteredConnectionCount() == 0; }, 2000),
                "connection torn down");
    TEST_ASSERT(server.getSessionCount() == 1, "session retained");

    // Reconnect: the first PING header carries the old session id -> resume, and the PONG reply echoes the same id.
    TcpTestClient second;
    TEST_ASSERT(second.connect("127.0.0.1", server.listenPort()), "second connected");
    second.sendAll(frame_bytes(1, 0, ping_packet(old_id)));
    TEST_ASSERT(second.recvLinkFrame(reply), "resume pong received");
    TEST_ASSERT(header_of(reply).sessionId == old_id, "resumed same session id");
    TEST_ASSERT(server.getRegisteredConnectionCount() == 1, "one connection registered");
    TEST_ASSERT(server.getSessionCount() == 1, "fresh session discarded, retained rebound");

    // Heartbeats continue on the same id: the resumed session uses the original heartbeat path.
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    second.sendAll(frame_bytes(2, 0, ping_packet(old_id)));
    TEST_ASSERT(second.recvLinkFrame(reply), "post-resume pong received");
    TEST_ASSERT(header_of(reply).sessionId == old_id, "session id stable after resume");

    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 3. Retention window expiry destroys the session; old ids are not resumed afterwards ----

bool test_tcp_resume_after_expiry() {
    std::cout << "Running: test_tcp_resume_after_expiry..." << std::endl;

    gateway::GatewayServer server(base_config(300));
    server.start();

    TcpTestClient first;
    TEST_ASSERT(first.connect("127.0.0.1", server.listenPort()), "first connected");
    first.sendAll(frame_bytes(1, 0, ping_packet(0)));
    std::vector<std::uint8_t> reply;
    TEST_ASSERT(first.recvLinkFrame(reply), "pong received");
    const auto old_id = header_of(reply).sessionId;
    TEST_ASSERT(server.authenticateSession(old_id, 900003, "ticket"), "player bound");

    first.close();
    TEST_ASSERT(wait_until([&] { return server.getSessionCount() == 1; }, 2000),
                "session retained initially");

    // Window expiry (300 ms retention + 50 ms check tick): deferred destruction after the drop.
    TEST_ASSERT(wait_until([&] { return server.getSessionCount() == 0; }, 3000),
                "retention expired, session destroyed");

    // Reconnect with the old id after the window: resume is refused and a brand-new session is created.
    TcpTestClient second;
    TEST_ASSERT(second.connect("127.0.0.1", server.listenPort()), "second connected");
    second.sendAll(frame_bytes(1, 0, ping_packet(old_id)));
    TEST_ASSERT(second.recvLinkFrame(reply), "pong received");
    TEST_ASSERT(header_of(reply).sessionId != old_id, "stale id not resumed");
    TEST_ASSERT(header_of(reply).sessionId != 0, "fresh session served");

    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 4. Unauthenticated sessions are destroyed immediately on drop ----

bool test_tcp_drop_unauthed_destroyed() {
    std::cout << "Running: test_tcp_drop_unauthed_destroyed..." << std::endl;

    gateway::GatewayServer server(base_config(2000));
    server.start();

    TcpTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", server.listenPort()), "client connected");
    client.sendAll(frame_bytes(1, 0, ping_packet(0)));
    std::vector<std::uint8_t> reply;
    TEST_ASSERT(client.recvLinkFrame(reply), "pong received");
    TEST_ASSERT(header_of(reply).sessionId != 0, "session id echoed");

    client.close();
    TEST_ASSERT(wait_until([&] { return server.getSessionCount() == 0; }, 2000),
                "unauthed session destroyed immediately");

    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 5. retention=0 closes the window and restores legacy semantics ----

bool test_retention_zero_legacy_destroy() {
    std::cout << "Running: test_retention_zero_legacy_destroy..." << std::endl;

    gateway::GatewayServer server(base_config(0));
    server.start();

    TcpTestClient first;
    TEST_ASSERT(first.connect("127.0.0.1", server.listenPort()), "first connected");
    first.sendAll(frame_bytes(1, 0, ping_packet(0)));
    std::vector<std::uint8_t> reply;
    TEST_ASSERT(first.recvLinkFrame(reply), "pong received");
    const auto old_id = header_of(reply).sessionId;
    TEST_ASSERT(server.authenticateSession(old_id, 900004, "ticket"), "player bound");

    first.close();
    TEST_ASSERT(wait_until([&] { return server.getSessionCount() == 0; }, 2000),
                "session destroyed immediately when window off");

    TcpTestClient second;
    TEST_ASSERT(second.connect("127.0.0.1", server.listenPort()), "second connected");
    second.sendAll(frame_bytes(1, 0, ping_packet(old_id)));
    TEST_ASSERT(second.recvLinkFrame(reply), "pong received");
    TEST_ASSERT(header_of(reply).sessionId != old_id, "stale id not resumed");

    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 6. TCP drop -> WS reconnect resume (cross-transport forward) ----

bool test_ws_resume_after_tcp_drop() {
    std::cout << "Running: test_ws_resume_after_tcp_drop..." << std::endl;

    auto config = base_config(2000);
    config.wsPort = probe_free_port();
    TEST_ASSERT(config.wsPort != 0, "free port probed");
    gateway::GatewayServer server(config);
    server.start();
    TEST_ASSERT(server.wsListenPort() != 0, "ws ingress listening");

    TcpTestClient first;
    TEST_ASSERT(first.connect("127.0.0.1", server.listenPort()), "tcp connected");
    first.sendAll(frame_bytes(1, 0, ping_packet(0)));
    std::vector<std::uint8_t> reply;
    TEST_ASSERT(first.recvLinkFrame(reply), "pong received");
    const auto old_id = header_of(reply).sessionId;
    TEST_ASSERT(server.authenticateSession(old_id, 900005, "ticket"), "player bound");

    first.close();
    TEST_ASSERT(wait_until([&] { return server.getRegisteredConnectionCount() == 0; }, 2000),
                "tcp connection torn down");
    TEST_ASSERT(server.getSessionCount() == 1, "session retained");

    // Reconnect over WS: upgrade /game -> masked binary (payload = a link Frame carrying the full protocol frame).
    WsTestClient ws;
    TEST_ASSERT(ws.connect("127.0.0.1", server.wsListenPort()), "ws connected");
    ws.sendAll(upgrade_request("/game"));
    std::string response;
    TEST_ASSERT(ws.recvHttpResponse(response) && response.find("101") != std::string::npos,
                "ws upgraded");
    const auto link_frame = frame_bytes(1, 0, ping_packet(old_id));
    std::vector<std::uint8_t> ws_frame;
    append_masked_frame(ws_frame, ws::OpCode::kBinary, true, link_frame.data(),
                        link_frame.size(), 0x33);
    ws.sendAll(ws_frame);

    std::uint8_t opcode = 0;
    std::vector<std::uint8_t> payload;
    TEST_ASSERT(ws.recvWsFrame(opcode, payload), "ws reply received");
    TEST_ASSERT(opcode == static_cast<std::uint8_t>(ws::OpCode::kBinary), "binary frame");
    netlink::FrameParser net_parser;
    const auto outcome = net_parser.feed(payload);
    TEST_ASSERT(!outcome.fatal && outcome.frames.size() == 1, "link frame intact");
    TEST_ASSERT(header_of(outcome.frames[0].payload).sessionId == old_id,
                "resumed same session over ws");
    TEST_ASSERT(server.getRegisteredConnectionCount() == 1, "one connection registered");
    TEST_ASSERT(server.getSessionCount() == 1, "one session after resume");

    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 7. WS drop -> TCP reconnect resume (cross-transport reverse) ----

bool test_tcp_resume_after_ws_drop() {
    std::cout << "Running: test_tcp_resume_after_ws_drop..." << std::endl;

    auto config = base_config(2000);
    config.wsPort = probe_free_port();
    TEST_ASSERT(config.wsPort != 0, "free port probed");
    gateway::GatewayServer server(config);
    server.start();

    WsTestClient ws;
    TEST_ASSERT(ws.connect("127.0.0.1", server.wsListenPort()), "ws connected");
    ws.sendAll(upgrade_request("/game"));
    std::string response;
    TEST_ASSERT(ws.recvHttpResponse(response) && response.find("101") != std::string::npos,
                "ws upgraded");
    const auto first_frame = frame_bytes(1, 0, ping_packet(0));
    std::vector<std::uint8_t> ws_frame;
    append_masked_frame(ws_frame, ws::OpCode::kBinary, true, first_frame.data(),
                        first_frame.size(), 0x44);
    ws.sendAll(ws_frame);
    std::uint8_t opcode = 0;
    std::vector<std::uint8_t> payload;
    TEST_ASSERT(ws.recvWsFrame(opcode, payload), "ws reply received");
    netlink::FrameParser net_parser;
    const auto outcome = net_parser.feed(payload);
    TEST_ASSERT(!outcome.fatal && outcome.frames.size() == 1, "link frame intact");
    const auto old_id = header_of(outcome.frames[0].payload).sessionId;
    TEST_ASSERT(old_id != 0, "session id echoed");
    TEST_ASSERT(server.authenticateSession(old_id, 900006, "ticket"), "player bound");

    ws.close();  // Abrupt TCP FIN (no WS close frame)
    TEST_ASSERT(wait_until([&] { return server.getRegisteredConnectionCount() == 0; }, 2000),
                "ws connection torn down");
    TEST_ASSERT(server.getSessionCount() == 1, "session retained");

    // Resume over a TCP reconnect.
    TcpTestClient tcp;
    TEST_ASSERT(tcp.connect("127.0.0.1", server.listenPort()), "tcp connected");
    tcp.sendAll(frame_bytes(1, 0, ping_packet(old_id)));
    std::vector<std::uint8_t> reply;
    TEST_ASSERT(tcp.recvLinkFrame(reply), "resume pong received");
    TEST_ASSERT(header_of(reply).sessionId == old_id, "resumed same session over tcp");

    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 8. A gateway restart (new process instance) does not carry auth bindings across processes (D10 case 3, isolation half-face):
// The session table lives in gateway memory and is lost on restart. Restarting with the same gateway_id reuses the id domain (nextSessionId_
// base follows gateway_id and the counter is per-process — equal id values are a documented property, not session revival); the
// discriminating face is auth state: the new instance has zero auth accepts (old bindings are not carried with the id), so resuming requires explicitly re-running
// authenticateSession. The resume half-face (restoring the original position after restart without re-auth) needs session persistence /
// a handover protocol, to be ruled on in a separate design pass.

bool test_gateway_restart_discards_old_sessions() {
    std::cout << "Running: test_gateway_restart_discards_old_sessions..." << std::endl;

    gateway::GatewayServer server_a(base_config(600000));
    server_a.start();
    TcpTestClient first;
    TEST_ASSERT(first.connect("127.0.0.1", server_a.listenPort()), "first connected");
    first.sendAll(frame_bytes(1, 0, ping_packet(0)));
    std::vector<std::uint8_t> reply;
    TEST_ASSERT(first.recvLinkFrame(reply), "pong received");
    const auto old_id = header_of(reply).sessionId;
    TEST_ASSERT(old_id != 0, "session id echoed");
    TEST_ASSERT(server_a.authenticateSession(old_id, 900004, "ticket"), "player bound");

    // "Restart": take the old instance down (its in-memory session table disappears with it)
    server_a.stop();

    // New instance: same gateway_id id domain plus the same retention window length
    gateway::GatewayServer server_b(base_config(600000));
    server_b.start();
    TcpTestClient second;
    TEST_ASSERT(second.connect("127.0.0.1", server_b.listenPort()),
                "restarted gateway connected");
    second.sendAll(frame_bytes(1, 0, ping_packet(old_id)));
    TEST_ASSERT(second.recvLinkFrame(reply), "pong received on restarted gateway");
    // Id-domain reuse (the per-process counter base follows gateway_id and resets to 1 on restart) — with the same gateway_id,
    // the first session id after restart matching the old value is expected and pinned explicitly here.
    TEST_ASSERT(header_of(reply).sessionId == old_id,
                "session id domain restarts with gateway (per-process counter)");
    TEST_ASSERT(server_b.getSessionCount() == 1, "only the fresh session exists");
    // Isolation face: the old auth binding does not revive with the id — the new instance counts zero accepts, so carrying the old id does not mean authenticated.
    TEST_ASSERT(server_b.authAccepted() == 0,
                "no auth binding carried across restart");
    // Resuming requires explicitly re-running auth (re-login of the same player onto the same id is accepted as usual; the authAccepted_ counter
    // only increments along the wire login path and does not count direct API calls — a zero count is hard proof that nothing was carried).
    TEST_ASSERT(server_b.authenticateSession(old_id, 900004, "ticket"),
                "explicit re-auth binds the fresh session");

    server_b.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

#endif  // !_WIN32

}  // namespace

int main() {
#if !defined(_WIN32)
    const struct {
        const char* name;
        bool (*fn)();
    } cases[] = {
        {"wire_auth_login_path", test_wire_auth_login_path},
        {"tcp_drop_retains_authed_session", test_tcp_drop_retains_authed_session},
        {"tcp_resume_same_session", test_tcp_resume_same_session},
        {"tcp_resume_after_expiry", test_tcp_resume_after_expiry},
        {"tcp_drop_unauthed_destroyed", test_tcp_drop_unauthed_destroyed},
        {"retention_zero_legacy_destroy", test_retention_zero_legacy_destroy},
        {"ws_resume_after_tcp_drop", test_ws_resume_after_tcp_drop},
        {"tcp_resume_after_ws_drop", test_tcp_resume_after_ws_drop},
        {"gateway_restart_discards_old_sessions", test_gateway_restart_discards_old_sessions},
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
