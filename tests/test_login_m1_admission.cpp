// Login M1 admission-face e2e tests (P4-4 batch 1: LoginM1AdmissionTests).
//
// Both sides of the seam wire in real implementations (same convention as
// gateway_m1_egress_tests):
//   1. admission_e2e: the login admission face (real codec handler --
//      GatewayAssignRequest decode, fake-session rule, GatewayAssignResponse
//      reply frame) <-> the gateway link admission service, full-chain
//      round-trip -- a valid ticket is accepted / a fake ticket is rejected
//      (a rejection means the real RPC was reached; the degradation-tolerant
//      face neither rejects nor blocks);
//   2. admission_unreachable: no peer listener = synchronous immediate
//      failure -> degradation tolerated (an absent admission face is not an
//      illegal session; the same seam held in the stub era).
// The link TCP base is out of scope on Windows; the test bodies idle.

#include "gateway/ingress/session_admission_service.hpp"
#include "login/m1_admission_server.hpp"
#include "apollo/net/link/tcp_transport.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"

#include <chrono>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#ifndef APOLLO_LOGIN_CONTRACT_ROUTE_JSON
#define APOLLO_LOGIN_CONTRACT_ROUTE_JSON ""
#endif

#ifndef APOLLO_GATEWAY_CONTRACT_ROUTE_JSON
#define APOLLO_GATEWAY_CONTRACT_ROUTE_JSON ""
#endif

#define TEST_ASSERT(cond, msg)                                                           \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL: " << (msg) << " (" << __FILE__ << ":" << __LINE__ << ")" \
                      << std::endl;                                                      \
            return false;                                                                \
        }                                                                                \
    } while (0)

namespace {

#if !defined(_WIN32)

namespace protocol = apollo::protocol;

// Fake-session rule: ticket == "t-ok" passes, everything else is rejected (the reply uses the real codec full frame).
std::vector<std::uint8_t> fake_login_handler(const std::uint8_t* frame, std::size_t size) {
    const std::vector<std::uint8_t> bytes(frame, frame + size);
    const auto header = protocol::MessageCodec::parseHeader(bytes);
    if (static_cast<protocol::MessageType>(header.type) !=
        protocol::MessageType::GATEWAY_ASSIGN_REQUEST) {
        protocol::GatewayAssignResponse bad;
        bad.success = false;
        bad.errorMessage = "unexpected frame type";
        return protocol::MessageCodec::encode(bad, header.sessionId);
    }
    protocol::GatewayAssignRequest req;
    const std::vector<std::uint8_t> body(bytes.begin() + sizeof(protocol::MessageHeader),
                                         bytes.end());
    protocol::MessageCodec::decodeBody(body, req);
    protocol::GatewayAssignResponse resp;
    resp.success = (req.loginTicket == "t-ok");
    resp.gatewayHost = "127.0.0.1";
    resp.gatewayPort = 9002;
    resp.token = req.loginTicket;
    if (!resp.success) {
        resp.errorMessage = "Invalid or expired session";
    }
    return protocol::MessageCodec::encode(resp, header.sessionId);
}

// Occupy a temporary port and release it (dead-port probe for the unreachable case).
std::uint16_t pick_dead_port() {
    apollo::net::link::TcpListener probe;
    if (!probe.start("127.0.0.1", 0)) {
        return 0;
    }
    return probe.port();
}

bool wait_peer_up(login::M1AdmissionServer& server) {
    for (int i = 0; i < 500 && !server.peerConnected(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return server.peerConnected();
}

bool wait_real_rpc(gateway::SessionAdmissionService& service) {
    // A rejection means the real RPC round-trip went through (the
    // degradation-tolerant face accepts even a fake ticket) -- the first
    // "fake ticket rejected" serves as the link-ready sentinel (convergence
    // budget for dial + handshake + redial backoff).
    for (int i = 0; i < 1000; ++i) {
        const auto r = service.admit({7, 9, "t-ok"});
        if (r.accepted) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

#endif // !_WIN32

bool test_admission_e2e() {
#if !defined(_WIN32)
    login::M1AdmissionConfig config;
    config.host = "127.0.0.1";
    config.port = 0;  // Kernel-assigned, read back via listenPort()
    config.route_json = APOLLO_LOGIN_CONTRACT_ROUTE_JSON;
    auto server = login::makeM1AdmissionServer(config, fake_login_handler);
    TEST_ASSERT(server->start(), "admission face starts");
    TEST_ASSERT(server->listenPort() != 0, "ephemeral port observed");

    auto service = gateway::makeLinkSessionAdmissionService(
        "127.0.0.1", server->listenPort(), APOLLO_GATEWAY_CONTRACT_ROUTE_JSON);
    TEST_ASSERT(service != nullptr, "gateway link admission starts");

    TEST_ASSERT(wait_peer_up(*server), "gateway dials in");
    TEST_ASSERT(wait_real_rpc(*service), "real rpc roundtrip reached");

    const auto ok = service->admit({7, 9, "t-ok"});
    TEST_ASSERT(ok.accepted, "valid ticket admitted");
    const auto bad = service->admit({7, 9, "t-bad"});
    TEST_ASSERT(!bad.accepted, "invalid ticket rejected");
    TEST_ASSERT(bad.rejectReason == "gateway admission rejected", "reject reason verbatim");

    service->shutdown();
    server->stop();
    return true;
#else
    std::cout << "SKIP (windows: link tcp base posix only)" << std::endl;
    return true;
#endif
}

bool test_admission_unreachable() {
#if !defined(_WIN32)
    const std::uint16_t dead_port = pick_dead_port();
    TEST_ASSERT(dead_port != 0, "dead port probed");

    auto service = gateway::makeLinkSessionAdmissionService(
        "127.0.0.1", dead_port, APOLLO_GATEWAY_CONTRACT_ROUTE_JSON);
    TEST_ASSERT(service != nullptr, "service starts (dial fails in background)");

    // Absent peer: call_async fails immediately unless the link is kUp -> degradation tolerated (no 500ms wait inside the face).
    const auto r = service->admit({7, 9, "t-any"});
    TEST_ASSERT(!r.accepted, "unreachable transport rejects admission");
    TEST_ASSERT(r.rejectReason == "login service unavailable", "unavailability reported");

    service->shutdown();
    return true;
#else
    std::cout << "SKIP (windows: link tcp base posix only)" << std::endl;
    return true;
#endif
}

} // namespace

int main() {
    const struct {
        const char* name;
        bool (*fn)();
    } cases[] = {
        {"admission_e2e", test_admission_e2e},
        {"admission_unreachable", test_admission_unreachable},
    };
    int failed = 0;
    for (const auto& c : cases) {
        if (!c.fn()) {
            std::cerr << "CASE FAILED: " << c.name << std::endl;
            ++failed;
        }
    }
    if (failed == 0) {
        std::cout << "LoginM1AdmissionTests: all "
                  << (sizeof(cases) / sizeof(cases[0])) << " cases passed" << std::endl;
        return 0;
    }
    std::cout << "LoginM1AdmissionTests: " << failed << " case(s) failed" << std::endl;
    return 1;
}
