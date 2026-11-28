// Zone M1 base face x login M1 base client e2e tests (P4-4 batch 3: ZoneM1BaseTests).
//
// Both sides of the seam factory are wired with real implementations (same convention as login_m1_admission_tests):
//   1. base_e2e: the base-app admission face (real codec, fake handler -- Activate/Bind replies,
//      AssignWorld answered with an Unknown error envelope [real base-app dispatch semantics; the routing verdict belongs to baseappmgr])
//      round-tripped end to end against the login base client face;
//   2. base_unreachable: peer not listening = synchronous immediate empty return -> the caller degrades along the seam
//      (transport absence != session fact; same seam as in the stub era).
// The link TCP underlay is not in this batch on Windows; the test bodies idle.

#include "player_store/m1_server.hpp"
#include "login/m1_base_client.hpp"
#include "apollo/net/link/tcp_transport.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"

#include <chrono>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#ifndef APOLLO_BASEAPP_CONTRACT_ROUTE_JSON
#define APOLLO_BASEAPP_CONTRACT_ROUTE_JSON ""
#endif

#ifndef APOLLO_LOGIN_CONTRACT_ROUTE_JSON
#define APOLLO_LOGIN_CONTRACT_ROUTE_JSON ""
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

// Fake handler mirroring real base-app dispatch along the same seam: Activate/Bind replies (field-level echo);
// AssignWorld and unknown types = an "Unknown message type" error envelope (the base-app dispatchRequest
// notes that the routing verdict belongs to apps/manager -- the error envelope's return trip is the precondition for the login seam's throw-and-degrade path).
std::vector<std::uint8_t> fake_base_handler(const std::uint8_t* frame, std::size_t size) {
    const std::vector<std::uint8_t> bytes(frame, frame + size);
    const auto header = protocol::MessageCodec::parseHeader(bytes);
    const std::vector<std::uint8_t> body(bytes.begin() + sizeof(protocol::MessageHeader),
                                         bytes.end());
    const auto msgType = static_cast<protocol::MessageType>(header.type);

    if (msgType == protocol::MessageType::PLAYER_ACTIVATE_REQUEST) {
        protocol::PlayerActivateRequest req;
        protocol::MessageCodec::decodeBody(body, req);
        protocol::PlayerActivateResponse resp;
        resp.success = req.playerId != 0;
        resp.playerId = req.playerId;
        if (!resp.success) {
            resp.errorMessage = "BaseApp rejected player activation";
        }
        return protocol::MessageCodec::encode(resp, header.sessionId);
    }
    if (msgType == protocol::MessageType::PLAYER_BIND_SESSION_REQUEST) {
        protocol::PlayerBindSessionRequest req;
        protocol::MessageCodec::decodeBody(body, req);
        protocol::PlayerBindSessionResponse resp;
        resp.success = req.sessionId != 0;
        if (!resp.success) {
            resp.errorMessage = "BaseApp rejected session binding";
        }
        return protocol::MessageCodec::encode(resp, header.sessionId);
    }

    protocol::ErrorMessage err;
    err.code = static_cast<std::uint32_t>(protocol::MessageType::ERROR);
    err.message = "Unknown message type";
    return protocol::MessageCodec::encode(err, header.sessionId);
}

// Occupy an ephemeral port and then release it (the dead-port probe for the unreachable case).
std::uint16_t pick_dead_port() {
    apollo::net::link::TcpListener probe;
    if (!probe.start("127.0.0.1", 0)) {
        return 0;
    }
    return probe.port();
}

bool wait_peer_up(login::M1BaseClient& client) {
    for (int i = 0; i < 500 && !client.peerUp(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return client.peerUp();
}

// Convenience wrapper for a synchronous whole-frame call (test use: encode frame -> call -> empty return means failure).
std::optional<std::vector<std::uint8_t>> call_frame(
    login::M1BaseClient& client, const std::vector<std::uint8_t>& frame) {
    return client.call(frame, std::chrono::milliseconds(500));
}

#endif // !_WIN32

bool test_base_e2e() {
#if !defined(_WIN32)
    player_store::PlayerStoreLinkServerConfig config;
    config.host = "127.0.0.1";
    config.port = 0;  // kernel-assigned, read back via listenPort()
    config.route_json = APOLLO_BASEAPP_CONTRACT_ROUTE_JSON;
    auto server = player_store::makePlayerStoreLinkServer(config, fake_base_handler);
    TEST_ASSERT(server->start(), "base face starts");
    TEST_ASSERT(server->listenPort() != 0, "ephemeral port observed");
    TEST_ASSERT(!server->peerConnected(), "no peer before dial");

    login::M1BaseClientConfig clientConfig;
    clientConfig.host = "127.0.0.1";
    clientConfig.port = server->listenPort();
    clientConfig.route_json = APOLLO_LOGIN_CONTRACT_ROUTE_JSON;
    auto client = login::makeM1BaseClient(clientConfig);
    TEST_ASSERT(client != nullptr, "login base client starts");

    TEST_ASSERT(wait_peer_up(*client), "client dials base face");
    // Handshake convergence is asynchronous in both directions (the client sees kUp first, the server a beat later) -- poll until equal rather than a single assert.
    for (int i = 0; i < 500 && !server->peerConnected(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    TEST_ASSERT(server->peerConnected(), "face observes handshake");

    // Activate: the success path echoes fields back and passes the sessionId through.
    protocol::PlayerActivateRequest activate;
    activate.playerId = 42;
    const auto activateResp =
        call_frame(*client, protocol::MessageCodec::encode(activate, 9));
    TEST_ASSERT(activateResp.has_value(), "activate roundtrip returns");
    {
        const auto header = protocol::MessageCodec::parseHeader(*activateResp);
        TEST_ASSERT(static_cast<protocol::MessageType>(header.type) ==
                        protocol::MessageType::PLAYER_ACTIVATE_RESPONSE,
                    "activate response frame type");
        TEST_ASSERT(header.sessionId == 9, "activate sessionId echoed");
        const std::vector<std::uint8_t> body(activateResp->begin() +
                                                 sizeof(protocol::MessageHeader),
                                             activateResp->end());
        protocol::PlayerActivateResponse parsed;
        protocol::MessageCodec::decodeBody(body, parsed);
        TEST_ASSERT(parsed.success && parsed.playerId == 42, "activate echo verbatim");
    }

    // Activate: the rejection path returns success=false verbatim (the login seam rejects for real based on this).
    activate.playerId = 0;
    const auto rejected =
        call_frame(*client, protocol::MessageCodec::encode(activate, 9));
    TEST_ASSERT(rejected.has_value(), "rejected activate roundtrip returns");
    {
        const std::vector<std::uint8_t> body(rejected->begin() +
                                                 sizeof(protocol::MessageHeader),
                                             rejected->end());
        protocol::PlayerActivateResponse parsed;
        protocol::MessageCodec::decodeBody(body, parsed);
        TEST_ASSERT(!parsed.success, "activate rejection verdict");
        TEST_ASSERT(parsed.errorMessage == "BaseApp rejected player activation",
                    "reject reason verbatim");
    }

    // Bind: success path.
    protocol::PlayerBindSessionRequest bind;
    bind.playerId = 42;
    bind.sessionId = 9;
    bind.gatewayId = 1;
    bind.gatewayAddr = "tcp://127.0.0.1:9002";
    const auto bindResp = call_frame(*client, protocol::MessageCodec::encode(bind, 9));
    TEST_ASSERT(bindResp.has_value(), "bind roundtrip returns");
    {
        const auto header = protocol::MessageCodec::parseHeader(*bindResp);
        TEST_ASSERT(static_cast<protocol::MessageType>(header.type) ==
                        protocol::MessageType::PLAYER_BIND_SESSION_RESPONSE,
                    "bind response frame type");
        const std::vector<std::uint8_t> body(bindResp->begin() +
                                                 sizeof(protocol::MessageHeader),
                                             bindResp->end());
        protocol::PlayerBindSessionResponse parsed;
        protocol::MessageCodec::decodeBody(body, parsed);
        TEST_ASSERT(parsed.success, "bind accepted");
    }

    // AssignWorld: base-app does not admit it (the routing verdict belongs to baseappmgr) -> an Unknown error envelope comes back.
    // The login seam's frame-type check throws on it -> caught and degraded (same seam as in the stub era; batch 4 swaps the face).
    protocol::PlayerAssignWorldRequest assign;
    assign.playerId = 42;
    const auto assignResp =
        call_frame(*client, protocol::MessageCodec::encode(assign, 9));
    TEST_ASSERT(assignResp.has_value(), "assign roundtrip returns");
    {
        const auto header = protocol::MessageCodec::parseHeader(*assignResp);
        TEST_ASSERT(static_cast<protocol::MessageType>(header.type) ==
                        protocol::MessageType::ERROR,
                    "assign gets error envelope");
        const std::vector<std::uint8_t> body(assignResp->begin() +
                                                 sizeof(protocol::MessageHeader),
                                             assignResp->end());
        protocol::ErrorMessage parsed;
        protocol::MessageCodec::decodeBody(body, parsed);
        TEST_ASSERT(parsed.message == "Unknown message type", "error text verbatim");
    }

    client->stop();
    server->stop();
    return true;
#else
    std::cout << "SKIP (windows: link tcp base posix only)" << std::endl;
    return true;
#endif
}

bool test_base_unreachable() {
#if !defined(_WIN32)
    const std::uint16_t dead_port = pick_dead_port();
    TEST_ASSERT(dead_port != 0, "dead port probed");

    login::M1BaseClientConfig clientConfig;
    clientConfig.host = "127.0.0.1";
    clientConfig.port = dead_port;
    clientConfig.route_json = APOLLO_LOGIN_CONTRACT_ROUTE_JSON;
    auto client = login::makeM1BaseClient(clientConfig);
    TEST_ASSERT(client != nullptr, "client starts (dial fails in background)");
    TEST_ASSERT(!client->peerUp(), "no peer on dead port");

    // Peer absent: call_async fails unless kUp -> empty return (it does not wait out the full timeout inside the face).
    protocol::PlayerActivateRequest activate;
    activate.playerId = 1;
    const auto resp =
        client->call(protocol::MessageCodec::encode(activate, 3),
                     std::chrono::milliseconds(500));
    TEST_ASSERT(!resp.has_value(), "unreachable transport returns empty");

    client->stop();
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
        {"base_e2e", test_base_e2e},
        {"base_unreachable", test_base_unreachable},
    };
    int failed = 0;
    for (const auto& c : cases) {
        if (!c.fn()) {
            std::cerr << "CASE FAILED: " << c.name << std::endl;
            ++failed;
        }
    }
    if (failed == 0) {
        std::cout << "ZoneM1BaseTests: all "
                  << (sizeof(cases) / sizeof(cases[0])) << " cases passed" << std::endl;
        return 0;
    }
    std::cout << "ZoneM1BaseTests: " << failed << " case(s) failed" << std::endl;
    return 1;
}
