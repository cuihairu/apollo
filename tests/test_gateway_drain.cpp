// Real gateway drain wiring tests (P4 drain batch; contracts 954/955, real localhost sockets).
//
// Coverage (semantics of session-and-online-directory §2 and gateway-topology-survey §2):
//   1. Drain lifecycle: begin closes the listener -> new connections rejected / existing connections served as usual (PING->
//      PONG); connections leave naturally -> drained terminal state (natural-drain detail); the listener
//      stays closed after the terminal state;
//   2. Forced stop at deadline: connections still online at the deadline -> all links torn down into drained (forced-stop result detail),
//      clients see EOF;
//   3. Acceptance-surface contract: unknown ops are explicitly rejected (not silently ignored); status snapshots are
//      correlated by request_id.
//
// Windows: the link TCP base is not part of the M1 batch (POSIX only) - the TCP test body is a no-op.

#include "gateway/gateway_server.hpp"

#include <chrono>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef APOLLO_GATEWAY_CONTRACT_ROUTE_JSON
#error "APOLLO_GATEWAY_CONTRACT_ROUTE_JSON not defined"
#endif

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <fstream>
#include <sstream>

#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/frame.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"
#endif

#define TEST_ASSERT(cond, msg) \
    do { \
        if (!(cond)) { \
            std::cerr << "  FAILED: " << msg << " at line " << __LINE__ << std::endl; \
            return false; \
        } \
    } while (0)

namespace {

#if !defined(_WIN32)

// Blocking test client (same standalone implementation contract as test_gateway_ingress).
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

private:
    int fd_ = -1;
};

namespace link = apollo::net::link;
namespace wire = apollo::net::wire;

using apollo::contract::gen::MsgId;

constexpr std::uint16_t kDrainRequestId = static_cast<std::uint16_t>(MsgId::gateway_drain_request);
constexpr std::uint16_t kDrainReplyId = static_cast<std::uint16_t>(MsgId::gateway_drain_reply);

std::vector<std::uint8_t> frame_bytes(std::uint32_t seq, std::uint8_t flags,
                                      const std::vector<std::uint8_t>& payload) {
    std::vector<std::uint8_t> out;
    apollo::net::link::append_frame(out, seq, flags, payload);
    return out;
}

// 955 reply ledger (ops-side projection; correlated by request_id)
struct DrainReply {
    std::uint64_t request_id = 0;
    bool ok = false;
    std::int32_t state = 0;
    std::uint64_t active = 0;
    std::string detail;
};

DrainReply* g_latest = nullptr;  // handler exit (pumped by the test thread -> single-threaded, no races)

// ops side (fleetctl projection): the active endpoint dials the gateway drain control acceptance surface, using the same routing table
struct OpsEnd {
    std::unique_ptr<link::RouteTable> table;
    std::unique_ptr<link::LinkManager> manager;

    bool start(std::uint16_t port) {
        table = std::make_unique<link::RouteTable>();
        std::ifstream in(APOLLO_GATEWAY_CONTRACT_ROUTE_JSON, std::ios::binary);
        if (!in) {
            return false;
        }
        std::ostringstream buffer;
        buffer << in.rdbuf();
        if (!link::load_route_table_json(buffer.str(), *table)) {
            return false;
        }
        link::LinkManagerConfig mc;
        mc.self_name = "fleetctl";
        mc.route_version = link::route_version_from_hash(table->schema_hash());
        manager = std::make_unique<link::LinkManager>(mc);

        link::EndpointConfig ep;
        ep.name = "gateway";
        ep.host = "127.0.0.1";
        ep.port = port;
        ep.role = link::EndpointRole::kActive;
        if (!manager->add_endpoint(ep)) {
            return false;
        }
        auto& dispatcher = manager->link("gateway")->dispatcher();
        dispatcher.set_route_table(table.get());
        dispatcher.allow_domain("internal");
        dispatcher.set_handler(
            kDrainReplyId,
            [](std::uint16_t, const std::uint8_t* data, std::size_t size) {
                std::vector<wire::FieldValue> fields;
                if (!wire::decode_payload(kDrainReplyId, data, size, fields)
                    || fields.size() != 6) {
                    return;
                }
                DrainReply r;
                r.request_id = static_cast<std::uint64_t>(fields[0].integer);
                r.ok = fields[2].integer != 0;
                r.state = static_cast<std::int32_t>(fields[3].integer);
                r.active = static_cast<std::uint64_t>(fields[4].integer);
                r.detail = fields[5].text;
                if (g_latest != nullptr) {
                    *g_latest = std::move(r);  // One send, one receive: the latest reply is the decision surface
                }
            });
        return true;
    }

    // 954 uplink (gateway_drain_request bare frame - the control-orchestration family does not use the 932 envelope)
    bool send_drain(std::uint64_t request_id, std::int32_t op, std::uint64_t deadline_s) {
        std::vector<wire::FieldValue> fields(3);
        fields[0].integer = static_cast<std::int64_t>(request_id);
        fields[1].integer = op;
        fields[2].integer = static_cast<std::int64_t>(deadline_s);
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kDrainRequestId, fields, payload)) {
            return false;
        }
        auto* peer = manager->link("gateway");
        return peer->send(kDrainRequestId, payload.data(), payload.size(),
                          link::SendClass::kReliable)
            == link::SendCode::kAccepted;
    }

    void pump() {
        manager->pump(static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count()));
    }
};

// Wait while pumping ops (the gateway pump runs on its own thread; the ops side is pumped by this test thread). reply =
// the expected reply landing point (stop when request_id matches).
template <typename Pred>
bool pump_until(OpsEnd& ops, Pred pred, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        ops.pump();
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ops.pump();
    return pred();
}

// One send, one receive: send 954 -> wait for the 955 with a matching request_id
bool drain_roundtrip(OpsEnd& ops, std::uint64_t request_id, std::int32_t op,
                     std::uint64_t deadline_s, DrainReply& out, int timeout_ms = 5000) {
    DrainReply got;
    g_latest = &got;
    const bool sent = ops.send_drain(request_id, op, deadline_s);
    const bool arrived = sent
        && pump_until(ops, [&] { return got.request_id == request_id; }, timeout_ms);
    g_latest = nullptr;
    out = got;
    return arrived;
}

bool wait_up(OpsEnd& ops) {
    return pump_until(ops,
                      [&] {
                          auto* peer = ops.manager->link("gateway");
                          return peer != nullptr
                              && peer->state() == link::LinkState::kUp;
                      },
                      5000);
}

// Start a gateway with a drain control surface (both the client ingress and the control surface use kernel-assigned ports)
struct ServerHarness {
    std::unique_ptr<gateway::GatewayServer> server;

    bool start() {
        gateway::GatewayConfig config;
        config.host = "127.0.0.1";
        config.port = 0;           // Client ingress: kernel-assigned
        config.controlM1Port = 0;  // Drain control surface: kernel-assigned (read back via drainControlPort)
        config.sessionTimeoutMs = 60000;
        config.heartbeatCheckIntervalMs = 1000;
        server = std::make_unique<gateway::GatewayServer>(config);
        server->start();
        return server->drainControlPort() != 0;
    }
};

// Drain lifecycle: begin -> new connections rejected / existing served -> natural departure -> drained -> listener still closed
bool test_gateway_drain_lifecycle() {
    std::cout << "Running: test_gateway_drain_lifecycle..." << std::endl;

    ServerHarness h;
    TEST_ASSERT(h.start(), "gateway started with drain control face");

    OpsEnd ops;
    TEST_ASSERT(ops.start(h.server->drainControlPort()), "ops end started");
    TEST_ASSERT(wait_up(ops), "ops link up");

    // serving snapshot (not draining)
    DrainReply r;
    TEST_ASSERT(drain_roundtrip(ops, 1, 2, 0, r), "serving status arrived");
    TEST_ASSERT(r.ok && r.state == 0, "serving state");
    TEST_ASSERT(r.active == 0, "no connections while serving");

    // Two existing connections
    TestClient a;
    TestClient b;
    TEST_ASSERT(a.connect("127.0.0.1", h.server->listenPort()), "client a connected");
    TEST_ASSERT(b.connect("127.0.0.1", h.server->listenPort()), "client b connected");
    pump_until(ops, [] { return false; }, 200);  // Pump a few ticks: connections land in the table
    // Start draining (idempotence is covered by repeated begin - see the two consecutive sends in roundtrip)
    TEST_ASSERT(drain_roundtrip(ops, 2, 1, 0, r), "begin drain accepted");
    TEST_ASSERT(r.ok && r.state == 1, "draining state");
    TEST_ASSERT(r.active == 2, "two existing connections served");

    TestClient newcomer;
    TEST_ASSERT(!newcomer.connect("127.0.0.1", h.server->listenPort()),
                "new connection refused after drain");

    // Repeated begin while already draining: idempotent (still draining, no state change, no rejection)
    TEST_ASSERT(drain_roundtrip(ops, 3, 1, 0, r), "repeated begin accepted");
    TEST_ASSERT(r.ok && r.state == 1, "still draining after repeated begin");

    // Existing connections are served as usual (PING->PONG)
    apollo::protocol::Ping ping;
    ping.timestamp = 777;
    const auto packet = apollo::protocol::MessageCodec::encode(ping, 0);
    a.sendAll(frame_bytes(1, 0, packet));
    std::vector<std::uint8_t> received;
    TEST_ASSERT(a.recvFrame(received), "existing connection still served (pong)");
    TEST_ASSERT(received.size() > sizeof(apollo::protocol::MessageHeader),
                "pong has header + body");

    // Natural departure -> drained (natural-drain detail)
    a.close();
    b.close();
    DrainReply drained;
    TEST_ASSERT(pump_until(ops,
                           [&] {
                               return drain_roundtrip(ops, 4, 2, 0, drained, 100)
                                   && drained.state == 2;
                           },
                           5000),
                "drained status arrived");
    TEST_ASSERT(drained.active == 0, "no active connections left");
    TEST_ASSERT(drained.detail.find("all client connections left") != std::string::npos,
                "natural drain detail");

    // Listener remains closed after the terminal state (new connections keep getting rejected)
    TEST_ASSERT(!newcomer.connect("127.0.0.1", h.server->listenPort()),
                "listener stays closed after drained");

    h.server->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Forced stop at deadline: connections still online at the deadline -> all links torn down into drained (forced-stop result made visible)
bool test_gateway_drain_deadline_force() {
    std::cout << "Running: test_gateway_drain_deadline_force..." << std::endl;

    ServerHarness h;
    TEST_ASSERT(h.start(), "gateway started with drain control face");

    OpsEnd ops;
    TEST_ASSERT(ops.start(h.server->drainControlPort()), "ops end started");
    TEST_ASSERT(wait_up(ops), "ops link up");

    TestClient a;
    TEST_ASSERT(a.connect("127.0.0.1", h.server->listenPort()), "client connected");
    pump_until(ops, [] { return false; }, 200);  // Pump a few ticks: connections land in the table

    // begin with a deadline: the forced stop is driven by the gateway pump thread itself (fleetctl only waits for the terminal state)
    DrainReply r;
    TEST_ASSERT(drain_roundtrip(ops, 1, 1, 1, r), "begin drain accepted");
    TEST_ASSERT(r.ok && r.state == 1, "draining state");

    DrainReply drained;
    TEST_ASSERT(pump_until(ops,
                           [&] {
                               return drain_roundtrip(ops, 2, 2, 0, drained, 100)
                                   && drained.state == 2;
                           },
                           8000),
                "drained status arrived");
    TEST_ASSERT(drained.detail.find("force-closed") != std::string::npos,
                "forced-stop detail names the force close");
    TEST_ASSERT(drained.active == 0, "no active connections after force close");
    TEST_ASSERT(a.waitEof(3000), "client saw the forced close (EOF)");

    h.server->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Handover under swap (face 1 + face 2 combined): after the old gateway starts draining, new connections are rejected there while the
// new gateway accepts and serves new connections in the same window (dual probes before and after the drain window); the old gateway's
// existing connections depart naturally into drained. Handover point = the second gateway; same-port handover (SO_REUSEPORT and other deployment surfaces) is out of scope for this test.
bool test_gateway_drain_replacement_serves_newcomers() {
    std::cout << "Running: test_gateway_drain_replacement_serves_newcomers..."
              << std::endl;

    ServerHarness ha;
    TEST_ASSERT(ha.start(), "old gateway started");
    ServerHarness hb;
    TEST_ASSERT(hb.start(), "replacement gateway started");

    OpsEnd ops_old;
    TEST_ASSERT(ops_old.start(ha.server->drainControlPort()), "old ops end started");
    TEST_ASSERT(wait_up(ops_old), "old ops link up");
    OpsEnd ops_new;
    TEST_ASSERT(ops_new.start(hb.server->drainControlPort()), "new ops end started");
    TEST_ASSERT(wait_up(ops_new), "new ops link up");

    // New gateway baseline: serving with no connections
    DrainReply r;
    TEST_ASSERT(drain_roundtrip(ops_new, 1, 2, 0, r), "replacement status arrived");
    TEST_ASSERT(r.ok && r.state == 0 && r.active == 0, "replacement serving idle");

    // Two existing connections on the old gateway -> start draining
    TestClient a;
    TestClient b;
    TEST_ASSERT(a.connect("127.0.0.1", ha.server->listenPort()),
                "old client a connected");
    TEST_ASSERT(b.connect("127.0.0.1", ha.server->listenPort()),
                "old client b connected");
    pump_until(ops_old, [] { return false; }, 200);  // Pump a few ticks: connections land in the table
    TEST_ASSERT(drain_roundtrip(ops_old, 2, 1, 0, r), "old gateway drain begin accepted");
    TEST_ASSERT(r.ok && r.state == 1 && r.active == 2,
                "old gateway draining with two connections");

    // Old gateway rejects new connections; the new gateway accepts them in the same window (face 1 handover surface)
    TestClient newcomer_old;
    TEST_ASSERT(!newcomer_old.connect("127.0.0.1", ha.server->listenPort()),
                "new connection refused at draining gateway");
    TestClient newcomer_new;
    TEST_ASSERT(newcomer_new.connect("127.0.0.1", hb.server->listenPort()),
                "new connection accepted at replacement gateway");
    pump_until(ops_new, [] { return false; }, 200);
    TEST_ASSERT(drain_roundtrip(ops_new, 3, 2, 0, r),
                "replacement status after newcomer");
    TEST_ASSERT(r.ok && r.state == 0 && r.active == 1,
                "replacement serving one newcomer");

    // New gateway serves the new connection as usual (PING->PONG, within the drain window)
    apollo::protocol::Ping ping;
    ping.timestamp = 888;
    newcomer_new.sendAll(frame_bytes(1, 0, apollo::protocol::MessageCodec::encode(ping, 0)));
    std::vector<std::uint8_t> received;
    TEST_ASSERT(newcomer_new.recvFrame(received),
                "replacement served newcomer (pong)");

    // Old gateway's existing connections depart naturally -> drained (face 2 natural drain)
    a.close();
    b.close();
    DrainReply drained;
    TEST_ASSERT(pump_until(ops_old,
                           [&] {
                               return drain_roundtrip(ops_old, 4, 2, 0, drained, 100)
                                   && drained.state == 2;
                           },
                           5000),
                "old gateway drained status arrived");
    TEST_ASSERT(drained.active == 0, "old gateway no active connections left");
    TEST_ASSERT(drained.detail.find("all client connections left") != std::string::npos,
                "old gateway natural drain detail");

    // New gateway service is uninterrupted after the old gateway finishes draining (second probe)
    apollo::protocol::Ping ping2;
    ping2.timestamp = 889;
    newcomer_new.sendAll(frame_bytes(2, 0, apollo::protocol::MessageCodec::encode(ping2, 0)));
    std::vector<std::uint8_t> received2;
    TEST_ASSERT(newcomer_new.recvFrame(received2),
                "replacement still serving after old gateway drained");

    ha.server->stop();
    hb.server->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// Acceptance-surface contract: unknown ops are explicitly rejected (not silent, named in the detail)
bool test_gateway_drain_unknown_op() {
    std::cout << "Running: test_gateway_drain_unknown_op..." << std::endl;

    ServerHarness h;
    TEST_ASSERT(h.start(), "gateway started with drain control face");

    OpsEnd ops;
    TEST_ASSERT(ops.start(h.server->drainControlPort()), "ops end started");
    TEST_ASSERT(wait_up(ops), "ops link up");

    DrainReply r;
    TEST_ASSERT(drain_roundtrip(ops, 1, 9, 0, r), "unknown op reply arrived");
    TEST_ASSERT(!r.ok, "unknown op rejected");
    TEST_ASSERT(r.detail.find("unknown op 9") != std::string::npos,
                "rejection names the op");
    TEST_ASSERT(r.state == 0, "state untouched");

    h.server->stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

#endif // !_WIN32

} // namespace

int main() {
    int failed = 0;
#if !defined(_WIN32)
    if (!test_gateway_drain_lifecycle()) ++failed;
    if (!test_gateway_drain_deadline_force()) ++failed;
    if (!test_gateway_drain_replacement_serves_newcomers()) ++failed;
    if (!test_gateway_drain_unknown_op()) ++failed;
#endif
    if (failed == 0) {
        std::cout << "ALL GATEWAY DRAIN TESTS PASSED" << std::endl;
        return 0;
    }
    std::cerr << failed << " gateway drain test(s) failed" << std::endl;
    return 1;
}
