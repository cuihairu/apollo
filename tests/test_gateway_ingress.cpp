// Real gateway ingress wiring tests (link frame framing + TCP base, real localhost sockets).
//
// Coverage:
//   1. Frame round-trip: inbound payload reaches the observer byte-identical; send reaches the client byte-identical via the outbound frame;
//   2. Peer EOF -> NormalClose disconnect event;
//   3. Corrupt payload trailer checksum -> fatal -> TransportError disconnect;
//   4. control frame (reserved for InterServerLink) -> disconnect as a contract-violating message;
//   5. close tears down the link via the handoff queue (call surface from a thread outside the pump);
//   6. send on an unknown connection is tolerated (no crash, no blow-up);
//   7. Reject at capacity (inbound connections beyond maxConnections are closed at accept);
//   8. Slow-reader kick (bounded backlog: outbound residue over the cap -> SlowConsumer disconnect);
//   9. Bounded handoff queue (drop the oldest at capacity; frame numbers are assigned on the drain side with no sequence gaps);
//   10. GatewayServer full-chain e2e: real TCP PING -> dispatch -> PONG reply.
//
// Windows: the link TCP base is not part of the M1 batch (POSIX only) - the TCP test body is a no-op,
// keeping only the factory smoke test (the null stub fallback can start and stop).

#include "gateway/gateway_server.hpp"
#include "gateway/ingress/client_ingress_server.hpp"
#include "gateway/ingress/tcp_client_ingress_server.hpp"
#include "apollo/net/link/frame.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"

#include <chrono>
#include <cstring>
#include <iostream>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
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

enum class EventKind { Opened, Packet, Closed };

struct RecordedEvent {
    EventKind kind{EventKind::Closed};
    gateway::ConnectionID connectionId{0};
    gateway::ClientEndpoint endpoint;
    gateway::DisconnectReason reason{gateway::DisconnectReason::TransportError};
    std::vector<std::uint8_t> payload;
};

class RecordingObserver final : public gateway::IClientIngressObserver {
public:
    void onConnectionOpened(gateway::ConnectionID connectionId,
                            const gateway::ClientEndpoint& endpoint) override {
        std::lock_guard<std::mutex> lock(mutex_);
        events_.push_back({EventKind::Opened, connectionId, endpoint,
                           gateway::DisconnectReason::NormalClose, {}});
    }

    void onPacketReceived(gateway::ConnectionID connectionId,
                          std::span<const std::uint8_t> payload) override {
        std::lock_guard<std::mutex> lock(mutex_);
        events_.push_back({EventKind::Packet, connectionId, {},
                           gateway::DisconnectReason::NormalClose,
                           {payload.begin(), payload.end()}});
    }

    void onConnectionClosed(gateway::ConnectionID connectionId,
                            gateway::DisconnectReason reason) override {
        std::lock_guard<std::mutex> lock(mutex_);
        events_.push_back({EventKind::Closed, connectionId, {}, reason, {}});
    }

    void onConnectionIdle(gateway::ConnectionID) override {}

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

// Blocking test client (standalone implementation, does not reuse the code under test's send/receive path).
class TestClient {
public:
    ~TestClient() { close(); }

    bool connect(const std::string& host, std::uint16_t port) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) {
            return false;
        }
        timeval tv{};
        tv.tv_sec = 10;  // per-receive timeout: guards against CI hangs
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

    // Receive one frame (internally uses the link parser to split the stream - frame format is part of the contract under test, framing helper reused)
    bool recvFrame(std::vector<std::uint8_t>& payload) {
        apollo::net::link::FrameParser parser;
        std::uint8_t buf[4096];
        for (;;) {
            const ssize_t n = ::recv(fd_, buf, sizeof buf, 0);
            if (n <= 0) {
                return false;
            }
            auto outcome = parser.feed(buf, static_cast<std::size_t>(n));
            if (outcome.fatal || outcome.frames.empty()) {
                return false;
            }
            payload = std::move(outcome.frames.front().payload);
            return true;
        }
    }

    // Wait for the peer to close the connection (EOF/error); return false and discard even if data arrives
    bool waitEof(int timeoutMs) {
        pollfd pfd{fd_, POLLIN, 0};
        if (::poll(&pfd, 1, timeoutMs) <= 0) {
            return false;
        }
        std::uint8_t buf[64];
        const ssize_t n = ::recv(fd_, buf, sizeof buf, 0);
        return n <= 0;
    }

    void close() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    // Underlying descriptor (used for reading multiple frames consecutively - recvFrame's single-frame semantics would lose buffered data).
    int fd() const { return fd_; }

    // Drain to EOF (slow-reader kick case: a large outbound residue is injected before the kick; a single-frame read cannot reach
// EOF - must keep reading until the peer's FIN/RST).
    bool drainToEof(int timeoutMs) {
        const auto deadline = std::chrono::steady_clock::now()
                              + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            pollfd pfd{fd_, POLLIN, 0};
            if (::poll(&pfd, 1, 50) <= 0) {
                continue;
            }
            std::uint8_t buf[65536];
            const ssize_t n = ::recv(fd_, buf, sizeof buf, 0);
            if (n > 0) {
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return true;  // Both EOF and a read error (RST) count as a disconnect received
        }
        return false;
    }

private:
    int fd_ = -1;
};

template <typename Pred>
bool pump_until(gateway::ClientIngressServer& ingress, Pred pred, int timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        ingress.pump();
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ingress.pump();
    return pred();
}

std::vector<std::uint8_t> frame_bytes(std::uint32_t seq, std::uint8_t flags,
                                      const std::vector<std::uint8_t>& payload) {
    std::vector<std::uint8_t> out;
    apollo::net::link::append_frame(out, seq, flags, payload);
    return out;
}

// ---- 1. Frame round-trip: inbound payload reaches the observer byte-identical; outbound frame reaches the client byte-identical ----
bool test_ingress_frame_roundtrip() {
    std::cout << "Running: test_ingress_frame_roundtrip..." << std::endl;

    RecordingObserver observer;
    auto ingress = gateway::makeTcpClientIngressServer("127.0.0.1", 0, 0);
    TEST_ASSERT(ingress != nullptr, "ingress factory non-null");
    ingress->setObserver(&observer);
    ingress->start();
    TEST_ASSERT(ingress->listenPort() != 0, "ephemeral port assigned");

    TestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "client connected");

    const std::vector<std::uint8_t> payload{0x01, 0x02, 0x03, 0x04};
    client.sendAll(frame_bytes(1, 0, payload));

    const auto inbound = payload;
    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Packet) == 1; },
                           2000),
                "packet reached observer");
    auto events = observer.snapshot();
    TEST_ASSERT(events.size() >= 2, "opened + packet events");
    TEST_ASSERT(events[0].kind == EventKind::Opened, "opened first");
    TEST_ASSERT(events[0].endpoint.address == "127.0.0.1", "peer address captured");
    TEST_ASSERT(events[0].endpoint.port != 0, "peer port captured");
    TEST_ASSERT(events[1].kind == EventKind::Packet, "packet second");
    TEST_ASSERT(events[1].payload == inbound, "payload intact");
    const auto connectionId = events[0].connectionId;

    const std::vector<std::uint8_t> outbound{0xAA, 0xBB, 0xCC};
    ingress->send(connectionId, outbound);
    TEST_ASSERT(pump_until(*ingress, [&] { return true; }, 0), "pumped once");
    std::vector<std::uint8_t> received;
    TEST_ASSERT(client.recvFrame(received), "client received a frame");
    TEST_ASSERT(received == outbound, "outbound payload intact");

    ingress->stop();
    client.close();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_ingress_eof_disconnect() {
    std::cout << "Running: test_ingress_eof_disconnect..." << std::endl;

    RecordingObserver observer;
    auto ingress = gateway::makeTcpClientIngressServer("127.0.0.1", 0, 0);
    ingress->setObserver(&observer);
    ingress->start();

    TestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "connected");
    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Opened) == 1; },
                           2000),
                "opened");

    client.close();
    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Closed) == 1; },
                           2000),
                "closed after EOF");
    const auto events = observer.snapshot();
    TEST_ASSERT(events.back().reason == gateway::DisconnectReason::NormalClose,
                "EOF is normal close");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_ingress_corrupt_payload_fatal() {
    std::cout << "Running: test_ingress_corrupt_payload_fatal..." << std::endl;

    RecordingObserver observer;
    auto ingress = gateway::makeTcpClientIngressServer("127.0.0.1", 0, 0);
    ingress->setObserver(&observer);
    ingress->start();

    TestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "connected");
    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Opened) == 1; },
                           2000),
                "opened");

    auto bytes = frame_bytes(1, 0, {0x11, 0x22, 0x33});
    bytes[bytes.size() - 5] ^= 0xFF;  // Corrupt the payload trailer byte -> pcrc fails -> fatal
    client.sendAll(bytes);

    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Closed) == 1; },
                           2000),
                "fatal closed");
    const auto events = observer.snapshot();
    TEST_ASSERT(events.back().reason == gateway::DisconnectReason::TransportError,
                "fatal is transport error");

    ingress->stop();
    client.close();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_ingress_control_frame_rejected() {
    std::cout << "Running: test_ingress_control_frame_rejected..." << std::endl;

    RecordingObserver observer;
    auto ingress = gateway::makeTcpClientIngressServer("127.0.0.1", 0, 0);
    ingress->setObserver(&observer);
    ingress->start();

    TestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "connected");
    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Opened) == 1; },
                           2000),
                "opened");

    // control frames are reserved for InterServerLink - a client sending one is a contract violation
    client.sendAll(frame_bytes(1, apollo::net::link::kFlagControl, {0x01}));

    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Closed) == 1; },
                           2000),
                "closed");
    const auto events = observer.snapshot();
    TEST_ASSERT(events.back().reason == gateway::DisconnectReason::TransportError,
                "contract-violating frame is transport error");

    ingress->stop();
    client.close();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_ingress_close_from_foreign_thread() {
    std::cout << "Running: test_ingress_close_from_foreign_thread..." << std::endl;

    RecordingObserver observer;
    auto ingress = gateway::makeTcpClientIngressServer("127.0.0.1", 0, 0);
    ingress->setObserver(&observer);
    ingress->start();

    TestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "connected");
    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Opened) == 1; },
                           2000),
                "opened");
    const auto connectionId = observer.snapshot().front().connectionId;

    std::thread closer([&] { ingress->close(connectionId,
                                           gateway::DisconnectReason::AdmissionRejected); });
    closer.join();

    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Closed) == 1; },
                           2000),
                "closed via handoff");
    TEST_ASSERT(observer.snapshot().back().reason
                    == gateway::DisconnectReason::AdmissionRejected,
                "reason preserved through handoff");
    TEST_ASSERT(client.waitEof(2000), "client socket closed by server");

    ingress->stop();
    client.close();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_ingress_send_unknown_connection_dropped() {
    std::cout << "Running: test_ingress_send_unknown_connection_dropped..." << std::endl;

    RecordingObserver observer;
    auto ingress = gateway::makeTcpClientIngressServer("127.0.0.1", 0, 0);
    ingress->setObserver(&observer);
    ingress->start();

    const std::vector<std::uint8_t> stray{0x01, 0x02};
    ingress->send(9999, stray);
    ingress->close(9999, gateway::DisconnectReason::NormalClose);
    ingress->pump();
    TEST_ASSERT(observer.snapshot().empty(), "no events for unknown connection");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_ingress_capacity_cap() {
    std::cout << "Running: test_ingress_capacity_cap..." << std::endl;

    RecordingObserver observer;
    auto ingress = gateway::makeTcpClientIngressServer("127.0.0.1", 0, 1);
    ingress->setObserver(&observer);
    ingress->start();

    TestClient first;
    TestClient second;
    TEST_ASSERT(first.connect("127.0.0.1", ingress->listenPort()), "first connected");
    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Opened) == 1; },
                           2000),
                "first admitted");

    TEST_ASSERT(second.connect("127.0.0.1", ingress->listenPort()), "second connected");
    pump_until(*ingress, [] { return false; }, 200);  // Pump a few rounds: cap rejection happens at accept
    TEST_ASSERT(observer.count(EventKind::Opened) == 1, "second not admitted");
    TEST_ASSERT(second.waitEof(2000), "second socket closed at accept");

    ingress->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 9. Bounded backlog: slow-reader kick (outbound residue over the cap -> SlowConsumer disconnect) ----
bool test_ingress_slow_consumer_kicked() {
    std::cout << "Running: test_ingress_slow_consumer_kicked..." << std::endl;

    RecordingObserver observer;
    auto ingress = gateway::makeTcpClientIngressServer("127.0.0.1", 0, 0);
    ingress->setObserver(&observer);
    ingress->start();

    TestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "connected");
    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Opened) == 1; },
                           2000),
                "opened");
    const auto connectionId = observer.snapshot().front().connectionId;

    // Client does not read: inject 8 MiB of outbound pressure (32 x 256 KiB), far beyond both kernel buffers and the
// kMaxTxBacklogBytes=2 MiB cap - the flush remainder stays in tx and the connection is kicked once over the cap
// (SlowConsumer; session retention and subsequent reconnection are upper-layer semantics - this test verifies the kick itself).
    const std::vector<std::uint8_t> big(256 * 1024, 0x7C);
    for (int i = 0; i < 32; ++i) {
        ingress->send(connectionId, big);
    }
    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Closed) == 1; },
                           8000),
                "slow consumer kicked closed");
    const auto events = observer.snapshot();
    TEST_ASSERT(events.back().reason == gateway::DisconnectReason::SlowConsumer,
                "close reason is slow consumer");
    TEST_ASSERT(client.drainToEof(2000), "client sees EOF after kick");

    ingress->stop();
    client.close();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 10. Bounded backlog: handoff queue drops the oldest at capacity (frame numbers assigned on the drain side, no sequence gaps) ----
bool test_ingress_handoff_cap_drops_oldest() {
    std::cout << "Running: test_ingress_handoff_cap_drops_oldest..." << std::endl;

    RecordingObserver observer;
    auto ingress = gateway::makeTcpClientIngressServer("127.0.0.1", 0, 0);
    ingress->setObserver(&observer);
    ingress->start();

    TestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", ingress->listenPort()), "connected");
    TEST_ASSERT(pump_until(*ingress, [&] { return observer.count(EventKind::Opened) == 1; },
                           2000),
                "opened");
    const auto connectionId = observer.snapshot().front().connectionId;

    // Deliver kMaxHandoffOps+50 sequenced payloads without pumping (4-byte local sequence): the oldest 50 are
// dropped and the retained numbers stay contiguous - exactly cap frames arrive, first sequence = 50, last = cap+49.
    constexpr std::size_t kSent = gateway::kMaxHandoffOps + 50;
    for (std::uint32_t i = 0; i < kSent; ++i) {
        std::vector<std::uint8_t> payload(4);
        std::memcpy(payload.data(), &i, 4);
        ingress->send(connectionId, payload);
    }

    TEST_ASSERT(pump_until(*ingress, [&] { return true; }, 0), "pumped once");

    // Receive kMaxHandoffOps frames consecutively (a standalone parser keeps feeding the stream, no intermediate buffer loss).
    apollo::net::link::FrameParser parser;
    std::vector<std::uint32_t> indices;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
    while (indices.size() < gateway::kMaxHandoffOps &&
           std::chrono::steady_clock::now() < deadline) {
        pollfd pfd{client.fd(), POLLIN, 0};
        if (::poll(&pfd, 1, 50) <= 0) {
            continue;
        }
        std::uint8_t buf[8192];
        const ssize_t n = ::recv(client.fd(), buf, sizeof buf, 0);
        if (n <= 0) {
            break;
        }
        const auto outcome = parser.feed(buf, static_cast<std::size_t>(n));
        TEST_ASSERT(!outcome.fatal, "frame stream intact after oldest-drop");
        for (const auto& frame : outcome.frames) {
            std::uint32_t v = 0;
            if (frame.payload.size() >= 4) {
                std::memcpy(&v, frame.payload.data(), 4);
            }
            indices.push_back(v);
        }
    }
    TEST_ASSERT(indices.size() == gateway::kMaxHandoffOps, "exactly cap ops delivered");
    TEST_ASSERT(indices.front() == 50, "oldest 50 ops dropped first");
    TEST_ASSERT(indices.back() == static_cast<std::uint32_t>(kSent) - 1, "newest op kept");

    ingress->stop();
    client.close();
    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_gateway_server_ping_pong_e2e() {
    std::cout << "Running: test_gateway_server_ping_pong_e2e..." << std::endl;

    gateway::GatewayConfig config;
    config.host = "127.0.0.1";
    config.port = 0;  // Kernel-assigned, read back via listenPort()
    config.sessionTimeoutMs = 60000;
    config.heartbeatCheckIntervalMs = 1000;

    gateway::GatewayServer server(config);
    server.start();
    TEST_ASSERT(server.listenPort() != 0, "gateway listening");

    TestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", server.listenPort()), "client connected");

    apollo::protocol::Ping ping;
    ping.timestamp = 12345;
    const auto packet = apollo::protocol::MessageCodec::encode(ping, 0);
    client.sendAll(frame_bytes(1, 0, packet));

    std::vector<std::uint8_t> received;
    TEST_ASSERT(client.recvFrame(received), "pong received");
    TEST_ASSERT(received.size() > sizeof(apollo::protocol::MessageHeader),
                "pong has header + body");
    apollo::protocol::MessageHeader header{};
    std::memcpy(&header, received.data(), sizeof header);
    TEST_ASSERT(header.type == static_cast<std::uint16_t>(apollo::protocol::MessageType::PONG),
                "reply is PONG");
    const std::vector<std::uint8_t> body(received.begin()
                                             + static_cast<long>(sizeof header),
                                         received.end());
    const auto pong = apollo::protocol::MessageCodec::decodeBody<apollo::protocol::Pong>(body);
    TEST_ASSERT(pong.timestamp == 12345, "timestamp echoed");
    TEST_ASSERT(server.getRegisteredConnectionCount() == 1, "one connection registered");

    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

#endif // !_WIN32

bool test_ingress_factory_smoke() {
    std::cout << "Running: test_ingress_factory_smoke..." << std::endl;

    // Factory works on both platforms: POSIX returns a real ingress, Windows falls back to the null stub - start/stop without exceptions.
    auto ingress = gateway::makeTcpClientIngressServer("127.0.0.1", 0, 0);
    TEST_ASSERT(ingress != nullptr, "factory returns an implementation");
    ingress->start();
    ingress->pump();
    (void)ingress->listenPort();
    ingress->stop();

    std::cout << "  PASSED" << std::endl;
    return true;
}

} // namespace

int main() {
    int failed = 0;
    if (!test_ingress_factory_smoke()) ++failed;
#if !defined(_WIN32)
    if (!test_ingress_frame_roundtrip()) ++failed;
    if (!test_ingress_eof_disconnect()) ++failed;
    if (!test_ingress_corrupt_payload_fatal()) ++failed;
    if (!test_ingress_control_frame_rejected()) ++failed;
    if (!test_ingress_close_from_foreign_thread()) ++failed;
    if (!test_ingress_send_unknown_connection_dropped()) ++failed;
    if (!test_ingress_capacity_cap()) ++failed;
    if (!test_ingress_slow_consumer_kicked()) ++failed;
    if (!test_ingress_handoff_cap_drops_oldest()) ++failed;
    if (!test_gateway_server_ping_pong_e2e()) ++failed;
#endif
    if (failed == 0) {
        std::cout << "ALL INGRESS TESTS PASSED" << std::endl;
        return 0;
    }
    std::cerr << failed << " ingress test(s) failed" << std::endl;
    return 1;
}
