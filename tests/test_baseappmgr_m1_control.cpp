// OnlineDirectory M1 control face × login/gateway client face e2e tests
// (P4-4 batch 4: OnlineDirectoryM1ControlTests).
//
// Seam factory with real implementations wired on both sides plus a **real
// OnlineDirectory dispatch face** (stronger than batch 3's fake handler:
// dispatchRequest passes straight through = zero divergence in session
// semantics, with genuine directory adjudication and route resolution):
//   1. control_e2e: dual dialer fan-out (login + gateway each handshake into
//      the table on the same face)
//      — AssignWorld lands in the real directory via the login client,
//      ResolveRoute backfills all fields via the gateway client, plus the
//      Ping / unknown-type wings;
//   2. control_unreachable: peer not listening = synchronous immediate empty
//      return → the caller's degraded seam.
// On Windows the link TCP base is out of scope for this batch; the case body
// idles.

#include "gateway/m1_route_client.hpp"
#include "login/m1_base_client.hpp"
#include "online_directory/m1_server.hpp"
#include "online_directory/online_directory.hpp"
#include "apollo/net/link/tcp_transport.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"

#include <chrono>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#ifndef APOLLO_BASEAPPMGR_CONTRACT_ROUTE_JSON
#define APOLLO_BASEAPPMGR_CONTRACT_ROUTE_JSON ""
#endif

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

// Occupy an ephemeral port then release it (dead-port probe for the
// unreachable case).
std::uint16_t pick_dead_port() {
    apollo::net::link::TcpListener probe;
    if (!probe.start("127.0.0.1", 0)) {
        return 0;
    }
    return probe.port();
}

// Handshake convergence is asynchronous in both directions (client sees kUp
// first, server one tick later) — poll for equality rather than a single
// assertion (macos-ci-yield-polls: sleep ≥2ms per tick; a bare spin always
// flakes).
bool wait_peer_up(login::M1BaseClient& client) {
    for (int i = 0; i < 500 && !client.peerUp(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return client.peerUp();
}

bool wait_peer_up(gateway::M1RouteClient& client) {
    for (int i = 0; i < 500 && !client.peerUp(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return client.peerUp();
}

#endif // !_WIN32

bool test_control_e2e() {
#if !defined(_WIN32)
    // Real OnlineDirectory (no start, purely in-memory directory face — same
    // as online_directory_tests); the handler passes straight to
    // dispatchRequest, with acceptance semantics identical to the nng REP path.
    online_directory::OnlineDirectory mgr(0);

    online_directory::M1ControlServerConfig serverConfig;
    serverConfig.host = "127.0.0.1";
    serverConfig.port = 0;  // kernel-assigned, read back via listenPort()
    serverConfig.route_json = APOLLO_BASEAPPMGR_CONTRACT_ROUTE_JSON;
    auto server = online_directory::makeM1ControlServer(
        serverConfig, [&mgr](const std::uint8_t* frame, std::size_t size) {
            return mgr.dispatchRequest(std::vector<std::uint8_t>(frame, frame + size));
        });
    TEST_ASSERT(server->start(), "control face starts");
    TEST_ASSERT(server->listenPort() != 0, "ephemeral port observed");
    TEST_ASSERT(server->peerCount() == 0, "no peers before dial");

    // Dialer one: login (AssignWorld placement-adjudication chain, batch 4,
    // peer_name="login").
    login::M1BaseClientConfig loginConfig;
    loginConfig.host = "127.0.0.1";
    loginConfig.port = server->listenPort();
    loginConfig.route_json = APOLLO_LOGIN_CONTRACT_ROUTE_JSON;
    loginConfig.peer_name = "login";
    auto loginClient = login::makeM1BaseClient(loginConfig);
    TEST_ASSERT(loginClient != nullptr, "login baseappmgr client starts");
    TEST_ASSERT(wait_peer_up(*loginClient), "login client dials control face");

    // Dialer two: gateway (ResolveRoute route-resolution chain) — two dialers
    // fan out on a single passive endpoint (table keyed by self-reported name,
    // peerCount reads back 2).
    gateway::M1RouteClientConfig gwConfig;
    gwConfig.host = "127.0.0.1";
    gwConfig.port = server->listenPort();
    gwConfig.route_json = APOLLO_GATEWAY_CONTRACT_ROUTE_JSON;
    auto gwClient = gateway::makeM1RouteClient(gwConfig);
    TEST_ASSERT(gwClient != nullptr, "gateway route client starts");
    TEST_ASSERT(wait_peer_up(*gwClient), "gateway client dials control face");
    for (int i = 0; i < 500 && server->peerCount() < 2; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    TEST_ASSERT(server->peerCount() == 2, "face observes both dialed peers");

    // AssignWorld via the login client → real OnlineDirectory placement
    // adjudication (genuine directory write).
    // L116 typed domains (cell/simulation epoch) are recorded with the
    // placement; L117 version domains stay separate — topology version and
    // route version are recorded with distinct values (2 ≠ 71), proving the
    // domains are not collapsed; L118 ownership domain (data write
    // generation) and simulation domain are recorded with distinct values
    // (88 ≠ 55) — the ownership generation is not written through the
    // simulation-domain wiring.
    protocol::PlayerAssignWorldRequest assign;
    assign.playerId = 42;
    assign.worldId = 7;
    assign.mapId = 3;
    assign.instanceId = 11;
    assign.spaceId = 5;
    assign.routeVersion = 2;
    assign.topologyVersion = 71;
    assign.cellId = 21;
    assign.simulationEpoch = 88;
    assign.writeGen = 55;
    assign.cellHost = "10.0.0.9";   // L122 gateway-direct endpoint discovery face: owning cell M1 endpoint
    assign.cellPort = 9200;
    assign.baseHost = "10.0.0.7";   // D12 per-Base settlement routing: owning Base M1 endpoint
    assign.basePort = 9501;
    const auto assignResp = loginClient->call(
        protocol::MessageCodec::encode(assign, 9), std::chrono::milliseconds(500));
    TEST_ASSERT(assignResp.has_value(), "assign roundtrip returns");
    {
        const auto header = protocol::MessageCodec::parseHeader(*assignResp);
        TEST_ASSERT(static_cast<protocol::MessageType>(header.type) ==
                        protocol::MessageType::PLAYER_ASSIGN_WORLD_RESPONSE,
                    "assign response frame type");
        TEST_ASSERT(header.sessionId == 9, "assign sessionId echoed");
        const std::vector<std::uint8_t> body(assignResp->begin() +
                                                 sizeof(protocol::MessageHeader),
                                             assignResp->end());
        protocol::PlayerAssignWorldResponse parsed;
        protocol::MessageCodec::decodeBody(body, parsed);
        TEST_ASSERT(parsed.success, "assign accepted by real directory");
        TEST_ASSERT(parsed.routeVersion == 2, "assign routeVersion echoed");
    }

    // The gateway-side binding writes directly to the directory (wire bind
    // face ≠ baseappmgr dispatch — co-located in the nng era), so ResolveRoute
    // has a complete binding + assignment to resolve. session_version = the
    // binding generation registered with the binding face (L116).
    apollo::game::base::SessionBinding binding;
    binding.session_id = 9;
    binding.gateway_id = 1;
    binding.gateway_addr = "tcp://127.0.0.1:9002";
    binding.session_version = 4;
    TEST_ASSERT(mgr.bindSession(42, binding), "session bound in directory");

    // ResolveRoute via the gateway client → all fields backfilled (genuine
    // resolution, not a fake echo).
    protocol::PlayerResolveRouteRequest resolve;
    resolve.playerId = 42;
    resolve.sessionId = 9;
    const auto resolveResp = gwClient->call(
        protocol::MessageCodec::encode(resolve, 9), std::chrono::milliseconds(500));
    TEST_ASSERT(resolveResp.has_value(), "resolve roundtrip returns");
    {
        const auto header = protocol::MessageCodec::parseHeader(*resolveResp);
        TEST_ASSERT(static_cast<protocol::MessageType>(header.type) ==
                        protocol::MessageType::PLAYER_RESOLVE_ROUTE_RESPONSE,
                    "resolve response frame type");
        const std::vector<std::uint8_t> body(resolveResp->begin() +
                                                 sizeof(protocol::MessageHeader),
                                             resolveResp->end());
        protocol::PlayerResolveRouteResponse parsed;
        protocol::MessageCodec::decodeBody(body, parsed);
        TEST_ASSERT(parsed.success, "resolve succeeds");
        TEST_ASSERT(parsed.playerId == 42 && parsed.sessionId == 9,
                    "resolve identity backfilled");
        TEST_ASSERT(parsed.worldId == 7 && parsed.mapId == 3 &&
                        parsed.instanceId == 11 && parsed.spaceId == 5 &&
                        parsed.routeVersion == 2,
                    "resolve assignment fields verbatim");
        TEST_ASSERT(parsed.topologyVersion == 71,
                    "resolve topology domain verbatim (L117)");
        TEST_ASSERT(parsed.cellId == 21 && parsed.simulationEpoch == 88,
                    "resolve typed domains verbatim (L116)");
        TEST_ASSERT(parsed.sessionVersion == 4,
                    "resolve session version verbatim (L116)");
        TEST_ASSERT(parsed.writeGen == 55,
                    "resolve ownership write generation verbatim (L118)");
        TEST_ASSERT(parsed.cellHost == "10.0.0.9" && parsed.cellPort == 9200,
                    "resolve direct cell endpoint verbatim (L122)");
        TEST_ASSERT(parsed.baseHost == "10.0.0.7" && parsed.basePort == 9501,
                    "resolve base endpoint verbatim (D12)");
        TEST_ASSERT(parsed.gatewayId == 1 &&
                        parsed.gatewayAddr == "tcp://127.0.0.1:9002",
                    "resolve binding fields verbatim");
    }

    // Unregistered player: real directory lookup misses → success=false (real
    // adjudication semantics, not transport absence).
    resolve.playerId = 77;
    resolve.sessionId = 0;
    const auto missResp = gwClient->call(
        protocol::MessageCodec::encode(resolve, 77), std::chrono::milliseconds(500));
    TEST_ASSERT(missResp.has_value(), "miss resolve roundtrip returns");
    {
        const std::vector<std::uint8_t> body(missResp->begin() +
                                                 sizeof(protocol::MessageHeader),
                                             missResp->end());
        protocol::PlayerResolveRouteResponse parsed;
        protocol::MessageCodec::decodeBody(body, parsed);
        TEST_ASSERT(!parsed.success, "miss resolve rejected by directory");
    }

    // Ping wings: observing that the accepting face is alive.
    protocol::Ping ping;
    ping.timestamp = 1234;
    const auto pongResp = loginClient->call(
        protocol::MessageCodec::encode(ping, 9), std::chrono::milliseconds(500));
    TEST_ASSERT(pongResp.has_value(), "ping roundtrip returns");
    {
        const auto header = protocol::MessageCodec::parseHeader(*pongResp);
        TEST_ASSERT(static_cast<protocol::MessageType>(header.type) ==
                        protocol::MessageType::PONG,
                    "ping gets pong frame");
    }

    // Unknown type: the "Unknown message type" error envelope returns (the
    // dispatch default wing).
    protocol::PlayerActivateRequest unknown;
    unknown.playerId = 1;
    const auto errResp = loginClient->call(
        protocol::MessageCodec::encode(unknown, 9), std::chrono::milliseconds(500));
    TEST_ASSERT(errResp.has_value(), "unknown roundtrip returns");
    {
        const auto header = protocol::MessageCodec::parseHeader(*errResp);
        TEST_ASSERT(static_cast<protocol::MessageType>(header.type) ==
                        protocol::MessageType::ERROR,
                    "unknown gets error envelope");
        const std::vector<std::uint8_t> body(errResp->begin() +
                                                 sizeof(protocol::MessageHeader),
                                             errResp->end());
        protocol::ErrorMessage parsed;
        protocol::MessageCodec::decodeBody(body, parsed);
        TEST_ASSERT(parsed.message == "Unknown message type", "error text verbatim");
    }

    gwClient->stop();
    loginClient->stop();
    server->stop();
    return true;
#else
    std::cout << "SKIP (windows: link tcp base posix only)" << std::endl;
    return true;
#endif
}

// 913/915/918 typed-domain codec round-trip (L116 first slice + L117 version
// domain separation + L118 ownership domain): new fields all return,
// version domains with different values are not collapsed, and legacy
// truncated frames with missing fields decode to default 0 (undeclared
// contract, so parsing does not blow up; old domains such as route version
// keep their original values).
bool test_player_record_wire_roundtrip() {
    { // 915 assign: topology/route versions split by domain with distinct
      // values + cell/simulation epoch with placement + ownership domain
        protocol::PlayerAssignWorldRequest assign;
        assign.playerId = 42;
        assign.worldId = 7;
        assign.mapId = 3;
        assign.instanceId = 11;
        assign.spaceId = 5;
        assign.routeVersion = 2;
        assign.topologyVersion = 71;
        assign.cellId = 21;
        assign.simulationEpoch = 88;
        assign.writeGen = 55;
        assign.cellHost = "10.0.0.9";
        assign.cellPort = 9200;
        assign.baseHost = "10.0.0.7";
        assign.basePort = 9501;
        const auto frame = protocol::MessageCodec::encode(assign, 9);
        const std::vector<std::uint8_t> body(frame.begin() + sizeof(protocol::MessageHeader),
                                             frame.end());
        const auto decoded =
            protocol::MessageCodec::decodeBody<protocol::PlayerAssignWorldRequest>(body);
        TEST_ASSERT(decoded.routeVersion == 2 && decoded.topologyVersion == 71 &&
                        decoded.cellId == 21 && decoded.simulationEpoch == 88,
                    "assign version domains stay distinct through roundtrip");
        TEST_ASSERT(decoded.writeGen == 55,
                    "assign ownership write generation roundtrip (L118)");
        TEST_ASSERT(decoded.cellHost == "10.0.0.9" && decoded.cellPort == 9200,
                    "assign direct cell endpoint roundtrip (L122)");
        TEST_ASSERT(decoded.baseHost == "10.0.0.7" && decoded.basePort == 9501,
                    "assign base endpoint roundtrip (D12)");
        const std::string legacy = R"({"playerId":42,"worldId":7,"mapId":3,)"
            R"("instanceId":11,"spaceId":5,"routeVersion":2})";
        const std::vector<std::uint8_t> legacyBody(legacy.begin(), legacy.end());
        const auto legacyDecoded =
            protocol::MessageCodec::decodeBody<protocol::PlayerAssignWorldRequest>(legacyBody);
        TEST_ASSERT(legacyDecoded.routeVersion == 2 &&
                        legacyDecoded.topologyVersion == 0 &&
                        legacyDecoded.cellId == 0 && legacyDecoded.simulationEpoch == 0 &&
                        legacyDecoded.writeGen == 0 &&
                        legacyDecoded.cellHost.empty() && legacyDecoded.cellPort == 0 &&
                        legacyDecoded.baseHost.empty() && legacyDecoded.basePort == 0,
                    "legacy assign keeps route domain, defaults new domains zero");
    }
    { // 913 bind: session binding generation
        protocol::PlayerBindSessionRequest bind;
        bind.playerId = 42;
        bind.sessionId = 9;
        bind.gatewayId = 1;
        bind.gatewayAddr = "tcp://127.0.0.1:9002";
        bind.sessionVersion = 4;
        const auto frame = protocol::MessageCodec::encode(bind, 9);
        const std::vector<std::uint8_t> body(frame.begin() + sizeof(protocol::MessageHeader),
                                             frame.end());
        const auto decoded =
            protocol::MessageCodec::decodeBody<protocol::PlayerBindSessionRequest>(body);
        TEST_ASSERT(decoded.sessionVersion == 4, "bind session version roundtrip");
        const std::string legacy = R"({"playerId":42,"sessionId":9,)"
            R"("gatewayId":1,"gatewayAddr":"tcp://127.0.0.1:9002"})";
        const std::vector<std::uint8_t> legacyBody(legacy.begin(), legacy.end());
        const auto legacyDecoded =
            protocol::MessageCodec::decodeBody<protocol::PlayerBindSessionRequest>(legacyBody);
        TEST_ASSERT(legacyDecoded.sessionVersion == 0,
                    "legacy bind defaults version zero");
    }
    { // 918 resolve: four version domains with distinct values returned in the
      // same frame + ownership domain + legacy truncated frame defaults
        protocol::PlayerResolveRouteResponse response;
        response.success = true;
        response.playerId = 42;
        response.sessionId = 9;
        response.gatewayId = 1;
        response.gatewayAddr = "tcp://127.0.0.1:9002";
        response.worldId = 7;
        response.mapId = 3;
        response.instanceId = 11;
        response.spaceId = 5;
        response.routeVersion = 2;
        response.topologyVersion = 71;
        response.cellId = 21;
        response.simulationEpoch = 88;
        response.sessionVersion = 4;
        response.writeGen = 55;
        response.cellHost = "10.0.0.9";
        response.cellPort = 9200;
        response.baseHost = "10.0.0.7";
        response.basePort = 9501;
        const auto frame = protocol::MessageCodec::encode(response, 9);
        const std::vector<std::uint8_t> body(frame.begin() + sizeof(protocol::MessageHeader),
                                             frame.end());
        const auto decoded =
            protocol::MessageCodec::decodeBody<protocol::PlayerResolveRouteResponse>(body);
        TEST_ASSERT(decoded.routeVersion == 2 && decoded.topologyVersion == 71 &&
                        decoded.simulationEpoch == 88 && decoded.sessionVersion == 4,
                    "resolve version domains stay distinct through roundtrip");
        TEST_ASSERT(decoded.writeGen == 55,
                    "resolve ownership write generation roundtrip (L118)");
        TEST_ASSERT(decoded.cellHost == "10.0.0.9" && decoded.cellPort == 9200,
                    "resolve direct cell endpoint roundtrip (L122)");
        TEST_ASSERT(decoded.baseHost == "10.0.0.7" && decoded.basePort == 9501,
                    "resolve base endpoint roundtrip (D12)");
        const std::string legacy = R"({"success":true,"playerId":42,"sessionId":9,)"
            R"("gatewayId":1,"gatewayAddr":"tcp://127.0.0.1:9002","worldId":7,)"
            R"("mapId":3,"instanceId":11,"spaceId":5,"routeVersion":2,)"
            R"("errorMessage":""})";
        const std::vector<std::uint8_t> legacyBody(legacy.begin(), legacy.end());
        const auto legacyDecoded =
            protocol::MessageCodec::decodeBody<protocol::PlayerResolveRouteResponse>(legacyBody);
        TEST_ASSERT(legacyDecoded.success && legacyDecoded.routeVersion == 2 &&
                        legacyDecoded.topologyVersion == 0 &&
                        legacyDecoded.cellId == 0 &&
                        legacyDecoded.simulationEpoch == 0 &&
                        legacyDecoded.sessionVersion == 0 &&
                        legacyDecoded.writeGen == 0 &&
                        legacyDecoded.cellHost.empty() && legacyDecoded.cellPort == 0 &&
                        legacyDecoded.baseHost.empty() && legacyDecoded.basePort == 0,
                    "legacy resolve keeps route domain, defaults new domains zero");
    }
    return true;
}

bool test_control_unreachable() {
#if !defined(_WIN32)
    const std::uint16_t dead_port = pick_dead_port();
    TEST_ASSERT(dead_port != 0, "dead port probed");

    gateway::M1RouteClientConfig gwConfig;
    gwConfig.host = "127.0.0.1";
    gwConfig.port = dead_port;
    gwConfig.route_json = APOLLO_GATEWAY_CONTRACT_ROUTE_JSON;
    auto gwClient = gateway::makeM1RouteClient(gwConfig);
    TEST_ASSERT(gwClient != nullptr, "client starts (dial fails in background)");
    TEST_ASSERT(!gwClient->peerUp(), "no peer on dead port");

    // Peer absent: call_async fails unless kUp → empty return (does not wait
    // out the full timeout inside the face).
    protocol::PlayerResolveRouteRequest resolve;
    resolve.playerId = 1;
    const auto resp = gwClient->call(protocol::MessageCodec::encode(resolve, 3),
                                     std::chrono::milliseconds(500));
    TEST_ASSERT(!resp.has_value(), "unreachable transport returns empty");

    gwClient->stop();
    return true;
#else
    std::cout << "SKIP (windows: link tcp base posix only)" << std::endl;
    return true;
#endif
}

// audit M3: acceptance exceptions turn into error responses — bad frames
// (truncated body raising in decode / garbage magic raising in header parse)
// must not escape the M1 pump thread (escaping means std::terminate kills the
// host process). Uses the production assembly path of mgr.start() (the
// acceptance lambda backstop wing matches the player_store M1 face); after the
// error envelope returns, PING works as usual (proof the pump thread is alive:
// before the fix the first send killed the process, and the case never reached
// the PING assertion).
bool test_control_corrupt_frame_error_response() {
#if !defined(_WIN32)
    online_directory::OnlineDirectory mgr(0);
    mgr.set_m1_face(0, APOLLO_BASEAPPMGR_CONTRACT_ROUTE_JSON);  // kernel-assigned
    mgr.start();
    TEST_ASSERT(mgr.listenPort() != 0, "m1 face listens");

    login::M1BaseClientConfig loginConfig;
    loginConfig.host = "127.0.0.1";
    loginConfig.port = mgr.listenPort();
    loginConfig.route_json = APOLLO_LOGIN_CONTRACT_ROUTE_JSON;
    loginConfig.peer_name = "login";
    auto loginClient = login::makeM1BaseClient(loginConfig);
    TEST_ASSERT(loginClient != nullptr, "client starts");
    TEST_ASSERT(wait_peer_up(*loginClient), "client dials face");

    // Bad frame one: truncated body (915 header intact, only 2 bytes of body
    // left) → decodeBody raises
    const auto good = protocol::MessageCodec::encode(protocol::PlayerAssignWorldRequest{}, 9);
    const std::vector<std::uint8_t> truncated(
        good.begin(), good.begin() + sizeof(protocol::MessageHeader) + 2);
    const auto badResp = loginClient->call(truncated, std::chrono::milliseconds(500));
    TEST_ASSERT(badResp.has_value(), "truncated body still answered");
    {
        const auto header = protocol::MessageCodec::parseHeader(*badResp);
        TEST_ASSERT(static_cast<protocol::MessageType>(header.type) ==
                        protocol::MessageType::ERROR,
                    "truncated body gets error envelope");
        const std::vector<std::uint8_t> body(badResp->begin() +
                                                 sizeof(protocol::MessageHeader),
                                             badResp->end());
        protocol::ErrorMessage parsed;
        protocol::MessageCodec::decodeBody(body, parsed);
        TEST_ASSERT(parsed.message == "Directory request rejected",
                    "rejection text verbatim");
    }

    // Bad frame two: garbage magic → parseHeader raises (same backstop wing)
    const std::vector<std::uint8_t> garbage(64, 0xAB);
    const auto bad2 = loginClient->call(garbage, std::chrono::milliseconds(500));
    TEST_ASSERT(bad2.has_value(), "garbage frame still answered");
    {
        const auto header = protocol::MessageCodec::parseHeader(*bad2);
        TEST_ASSERT(static_cast<protocol::MessageType>(header.type) ==
                        protocol::MessageType::ERROR,
                    "garbage frame gets error envelope");
    }

    // Face alive: subsequent PING accepted as usual
    protocol::Ping ping;
    ping.timestamp = 1;
    const auto pong = loginClient->call(protocol::MessageCodec::encode(ping, 9),
                                        std::chrono::milliseconds(500));
    TEST_ASSERT(pong.has_value(), "face alive after corrupt frames");
    {
        const auto header = protocol::MessageCodec::parseHeader(*pong);
        TEST_ASSERT(static_cast<protocol::MessageType>(header.type) ==
                        protocol::MessageType::PONG,
                    "ping gets pong after corrupt frames");
    }

    loginClient->stop();
    mgr.stop();
    return true;
#else
    std::cout << "SKIP (windows: link tcp base posix only)" << std::endl;
    return true;
#endif
}

} // namespace

// Stale-session late input rejected (L120, D07 §3.2): within the same
// session thread, OnlineDirectory::bindSession rejects rebinding at a lower
// generation — direct call into the real directory (same pattern as
// control_e2e). Assertions:
//   (1) first bind v4 accepted; (2) same-thread rebind v5 accepted;
//   (3) late v4 rejected (the binding does not rewind);
//   (4) new thread across sessions with v1 accepted (the gateway-restart
//     bindGeneration-resets-to-1 shape — fresh logins are not mistakenly
//     killed); (5) legacy undeclared v0 still accepted (the wire
//     missing-field-decodes-to-default contract).
bool test_stale_session_bind_rejected() {
#if !defined(_WIN32)
    online_directory::OnlineDirectory mgr(0);
    apollo::game::base::SessionBinding b;
    b.session_id = 9;
    b.gateway_id = 1;
    b.gateway_addr = "tcp://127.0.0.1:9002";
    b.session_version = 4;
    TEST_ASSERT(mgr.bindSession(42, b), "first bind accepted");
    b.session_version = 5;
    TEST_ASSERT(mgr.bindSession(42, b), "same-session rebind accepted");
    TEST_ASSERT(mgr.resolveSessionBinding(42)->session_version == 5,
                "rebind advances version");
    b.session_version = 4;
    TEST_ASSERT(!mgr.bindSession(42, b), "stale same-session bind rejected");
    TEST_ASSERT(mgr.resolveSessionBinding(42)->session_version == 5,
                "stale bind does not rewind binding");
    b.session_id = 10;
    b.session_version = 1;
    TEST_ASSERT(mgr.bindSession(42, b), "cross-session new bind accepted");
    b.session_id = 11;
    b.session_version = 0;
    TEST_ASSERT(mgr.bindSession(42, b), "undeclared version accepted");
    mgr.stop();
#endif
    return true;
}

int main() {
    const struct {
        const char* name;
        bool (*fn)();
    } cases[] = {
        {"control_e2e", test_control_e2e},
        {"player_record_wire_roundtrip", test_player_record_wire_roundtrip},
        {"control_unreachable", test_control_unreachable},
        {"control_corrupt_frame_error_response", test_control_corrupt_frame_error_response},
        {"stale_session_bind_rejected", test_stale_session_bind_rejected},
    };
    int failed = 0;
    for (const auto& c : cases) {
        if (!c.fn()) {
            std::cerr << "CASE FAILED: " << c.name << std::endl;
            ++failed;
        }
    }
    if (failed == 0) {
        std::cout << "OnlineDirectoryM1ControlTests: all "
                  << (sizeof(cases) / sizeof(cases[0])) << " cases passed" << std::endl;
        return 0;
    }
    std::cout << "OnlineDirectoryM1ControlTests: " << failed << " case(s) failed" << std::endl;
    return 1;
}
