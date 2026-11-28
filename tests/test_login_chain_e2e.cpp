// Login end-to-end chain (L174): authentication -> gateway session -> Base activation via database ->
// World admission/assignment -> cell entity creation.
//
// In-process real implementations wired directly (each seam — login_m1_admission / gateway_base_activation /
// gateway_push_downlink — accepted separately; this batch strings the four stages into one real chain):
//   1. base = StoreHost (PlayerStore M1 face) + seeded profile;
//   2. login = LoginServer (m1Enabled admission face + worldStoreM1Port=base face +
//      built-in OnlineDirectory — World admission assignment lands in the directory);
//   3. world+cell = CellHost (WorldApp management face + cell registration client);
//   4. gateway = GatewayServer (loginM1Port=login admission face + baseM1Port=base
//      face + worldM1Port=world management face);
//   5. Real TCP client connects to gateway -> PING creates session -> login-side LOGIN_REQUEST
//      authenticates and issues loginTicket (real session) -> gateway.authenticateSession goes through
//      login M1 admission + base activation + directory World admission -> client sends
//      CELL_CREATE_ENTITY -> gateway -> world -> cell creates entity.
// Asserted sources of truth: cell.resolveIntentPlayer(session) == player id (entity in AOI),
// Base anchor Online + SessionBinding written, login session valid.
// Windows: TCP/M1 link base is not part of this batch; the test body is a no-op.

#include "gateway/gateway_server.hpp"
#include "login/login_server.hpp"
#include "world_app/world_app.hpp"
#include "cell_host.hpp"
#include "store_host.hpp"
#include "apollo/net/link/frame.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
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
namespace protocol = apollo::protocol;
namespace wire = apollo::net::wire;

#if !defined(_WIN32)

const auto kTick = std::chrono::milliseconds(2);

const char* kRouteJson = APOLLO_TEST_ROUTE_JSON;

using apollo::contract::gen::MsgId;
constexpr std::uint16_t id_of(MsgId id) { return static_cast<std::uint16_t>(id); }

template <typename Pred>
bool wait_until(Pred pred, int timeout_ms) {
    for (int waited = 0; waited < timeout_ms; waited += 2) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(kTick);
    }
    return pred();
}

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

struct TemporaryDirectory {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("apollo-login-chain-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ~TemporaryDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::vector<std::uint8_t> frame_bytes(std::uint32_t seq, std::uint8_t flags,
                                      const std::vector<std::uint8_t>& payload) {
    std::vector<std::uint8_t> out;
    netlink::append_frame(out, seq, flags, payload);
    return out;
}

class TcpTestClient {
public:
    ~TcpTestClient() { close(); }

    bool connect(const std::string& host, std::uint16_t port) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) return false;
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 200000;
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
                if (n < 0 && errno == EINTR) continue;
                return;
            }
            off += static_cast<std::size_t>(n);
        }
    }

    bool recvLinkFrame(std::vector<std::uint8_t>& payload) {
        for (;;) {
            if (!pending_.empty()) {
                payload = std::move(pending_.front());
                pending_.pop_front();
                return true;
            }
            if (!fill()) return false;
            const auto outcome = parser_.feed(buf_.data(), buf_.size());
            if (outcome.fatal) return false;
            buf_.clear();
            for (auto& frame : outcome.frames) {
                pending_.push_back(std::move(frame.payload));
            }
        }
    }

    void close() {
        if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
    }

private:
    bool fill() {
        std::uint8_t chunk[4096];
        const ssize_t n = ::recv(fd_, chunk, sizeof chunk, 0);
        if (n <= 0) return false;
        buf_.insert(buf_.end(), chunk, chunk + n);
        return true;
    }
    int fd_ = -1;
    std::vector<std::uint8_t> buf_;
    netlink::FrameParser parser_;
    std::deque<std::vector<std::uint8_t>> pending_;
};

protocol::MessageHeader header_of(const std::vector<std::uint8_t>& frame) {
    return protocol::MessageCodec::parseHeader(frame.data(), frame.size());
}

protocol::CellCreateEntity make_player_spawn(std::uint64_t player_id,
                                             std::uint64_t space_id = 0) {
    protocol::CellCreateEntity msg;
    msg.entityId = player_id;
    msg.entityType = protocol::EntityType::PLAYER;
    msg.spaceId = space_id;
    return msg;
}

// ---- base / login / world+cell / gateway assembly ----

player_store::PlayerStoreConfig base_store_config(const std::filesystem::path& dir) {
    player_store::PlayerStoreConfig config;
    config.host = "127.0.0.1";
    config.m1Enabled = true;
    config.m1Port = 0;
    config.m1SelfName = "base";
    config.m1RouteJson = kRouteJson;
    config.dataDir = (dir / "players").string();
    config.journalPath = (dir / "journal/persist.log").string();
    return config;
}

login::LoginConfig login_config() {
    login::LoginConfig config;
    config.host = "127.0.0.1";
    config.m1Enabled = true;
    config.m1Port = 0;                 // kernel assigns admission face port (read back via admissionPort)
    config.m1RouteJson = kRouteJson;
    config.m1OnlineDirectoryHost = "127.0.0.1";
    config.directoryEnabled = true;    // built-in OnlineDirectory (World admission assignment)
    config.directoryPort = 0;          // kernel-assigned
    config.directoryEpochPath.clear(); // no persistence attached (in-process chain stays off disk)
    return config;
}

gateway::GatewayConfig gateway_config(std::uint16_t world_m1_port,
                                      std::uint16_t login_m1_port,
                                      std::uint16_t base_m1_port,
                                      std::uint32_t gateway_id = 77) {
    gateway::GatewayConfig config;
    config.host = "127.0.0.1";
    config.port = probe_free_port();
    config.sessionTimeoutMs = 600000;
    config.heartbeatCheckIntervalMs = 50;
    config.controlM1Port = 0;
    config.worldM1Host = "127.0.0.1";
    config.worldM1Port = world_m1_port;
    config.worldM1RouteJson = kRouteJson;
    config.loginM1Host = "127.0.0.1";
    config.loginM1Port = login_m1_port;
    config.baseM1Host = "127.0.0.1";
    config.baseM1Port = base_m1_port;
    config.gatewayId = gateway_id;
    return config;
}

// ---- Full chain: real TCP client -> gateway -> (login admission / base activation /
//      world+cell) ----
bool login_chain_creates_cell_entity() {
    TemporaryDirectory files;

    // 1. base: PlayerStore M1 face + seed player1 (login authenticates user 1001).
    StoreHost base(base_store_config(files.path), 0, 0, 0, 0);
    TEST_ASSERT(base.store->m1_listen_port() != 0, "base face did not listen");
    TEST_ASSERT(base.store->adoptPlayer(1001, "", 0, 0, 2), "seed player 1001 profile");

    // 2. login: admission face + base client face + built-in OnlineDirectory (World admission).
    auto lconfig = login_config();
    lconfig.worldStoreM1Host = "127.0.0.1";
    lconfig.worldStoreM1Port = base.store->m1_listen_port();
    login::LoginServer login(lconfig);
    login.start();
    TEST_ASSERT(login.admissionPort() != 0, "login admission face up");
    TEST_ASSERT(login.onlineDirectory() != nullptr, "login online directory up");
    TEST_ASSERT(wait_until([&] { return login.baseActivationReady(); }, 3000),
                "login base activation link up");

    // 6a. Occupy a login session slot (dummy) so the later real login's login session id differs from the
    // gateway session id (the two id spaces are independent) — proves admission relies on the ticket
    // as the cross-end credential, not on coincidental id alignment.
    protocol::LoginRequest dummyReq;
    dummyReq.username = "player1";
    dummyReq.password = "pass1";
    const auto dummyResp = login.dispatchRequest(
        protocol::MessageCodec::encode(dummyReq, 0));
    TEST_ASSERT(dummyResp.size() > sizeof(protocol::MessageHeader), "dummy login response");
    protocol::LoginResponse parsedDummy;
    protocol::MessageCodec::decodeBody(
        std::vector<std::uint8_t>(dummyResp.begin() + sizeof(protocol::MessageHeader),
                                  dummyResp.end()), parsedDummy);
    TEST_ASSERT(parsedDummy.success, "dummy login accepted");

    // 3. world + cell: management face + cell registration client.
    world_app::WorldAppConfig wconfig;
    wconfig.worldId = 1;
    wconfig.host = "127.0.0.1";
    wconfig.m1Port = 0;
    wconfig.m1RouteJson = kRouteJson;
    wconfig.tickRateMs = 20;
    auto world = std::make_unique<world_app::WorldApp>(wconfig);
    world->start();
    TEST_ASSERT(world->isRunning(), "world starts");
    cell_test::CellHost cell;
    cell.config = wconfig;
    TEST_ASSERT(cell.start(world->m1Link().listenPort(), 21, 0, &world->m1Link()),
                "cell host starts");
    cell.set_world_link(&world->m1Link());
    cell.pump_until_registered();
    TEST_ASSERT(cell.registered(), "cell registered with world");

    // 4. gateway: all three faces wired — login admission + base activation + world M1.
    auto gconfig = gateway_config(world->m1Link().listenPort(),
                                  login.admissionPort(),
                                  base.store->m1_listen_port());
    gateway::GatewayServer gateway(gconfig);
    gateway.start();

    // 5. Real client connects to gateway -> PING creates session.
    TcpTestClient client;
    TEST_ASSERT(client.connect("127.0.0.1", gconfig.port), "tcp client connects");
    protocol::Ping ping;
    ping.timestamp = 1;
    client.sendAll(frame_bytes(1, 0,
        protocol::MessageCodec::encode(ping, 0)));
    std::vector<std::uint8_t> reply;
    TEST_ASSERT(client.recvLinkFrame(reply), "ping pong received");
    const auto session_id = header_of(reply).sessionId;
    TEST_ASSERT(session_id != 0, "gateway session created");

    // Pre-stamp layout/route generation (L120 topology + route producer wiring): login's initial
    // placement (preparePlayerOnline writes the directory while handling LOGIN_REQUEST) reads the layout
    // generation and position route watermark from the directory registry — inject the 968 projection for
    // (world=1, space=1) before the login request (topology 71 / assignment version 5); otherwise the
    // registry is still empty at login time = undeclared 0.
    // Use assignment version 5 (different from the old hardcoded 1): the route_version assertion uses it
    // to distinguish a real producer.
    login::SpacePositionProjection proj;
    proj.world_id = 1;
    proj.space_id = 1;
    proj.cell_id = 21;
    proj.assignment_version = 5;
    proj.topology_version = 71;
    proj.management_epoch = 3;
    proj.ready = true;
    proj.cell_host = "10.0.0.9";  // L122 direct endpoint discovery face: owning cell M1 listen endpoint
    proj.cell_port = 9200;
    TEST_ASSERT(login.positionProjectionRegistry()->apply_projection(proj, 0) ==
                    login::ProjectionVerdict::kApplied,
                "projection injected before login");

    // 6. Login side authenticates and issues loginTicket (real session: player1/pass1 -> 1001;
    // at this point login session id = 2, gateway session id = 1 — ids differ).
    protocol::LoginRequest loginReq;
    loginReq.username = "player1";
    loginReq.password = "pass1";
    const auto loginResp = login.dispatchRequest(
        protocol::MessageCodec::encode(loginReq, 0));
    TEST_ASSERT(loginResp.size() > sizeof(protocol::MessageHeader), "login response");
    const auto lh = header_of(loginResp);
    TEST_ASSERT(lh.type == static_cast<std::uint16_t>(protocol::MessageType::LOGIN_RESPONSE),
                "login response type");
    protocol::LoginResponse parsedLogin;
    protocol::MessageCodec::decodeBody(
        std::vector<std::uint8_t>(loginResp.begin() + sizeof(protocol::MessageHeader),
                                  loginResp.end()), parsedLogin);
    TEST_ASSERT(parsedLogin.success, "login accepted");
    TEST_ASSERT(parsedLogin.playerId == 1001, "login player id");
    TEST_ASSERT(!parsedLogin.loginTicket.empty(), "login ticket issued");
    TEST_ASSERT(parsedLogin.gatewayHost == "127.0.0.1", "gateway host in response");
    TEST_ASSERT(parsedLogin.gatewayPort != 0, "gateway port in response");

    // 7. Gateway admission (real ticket validation via login M1) + base activation + directory World admission.
    TEST_ASSERT(wait_until([&] { return gateway.baseActivationReady(); }, 3000),
                "base activation link up");
    // A bogus ticket must be rejected by the real login admission face (face present = no pass without authoritative confirmation).
    TEST_ASSERT(!gateway.authenticateSession(session_id, 1001, "t-bogus"),
                "bogus login ticket rejected");
    TEST_ASSERT(gateway.authenticateSession(session_id, 1001, parsedLogin.loginTicket),
                "gateway auth accepted with real login ticket");
    // Login placement carries the registry layout generation (no longer always 0/undeclared).
    const auto assigned =
        login.onlineDirectory()->resolveWorldAssignment(1001);
    TEST_ASSERT(assigned.has_value(), "assignment recorded");
    TEST_ASSERT(assigned->topology_version == 71,
                "admission stamps layout epoch from projection registry");
    // Route version is no longer the fake value 1: it equals the projection assignment version watermark (L120 route producer wiring).
    TEST_ASSERT(assigned->route_version == 5,
                "admission stamps position route watermark from projection registry");
    // Placement carries the owning cell's direct endpoint (L122 gateway->cell direct endpoint discovery face).
    TEST_ASSERT(assigned->cell_host == "10.0.0.9" && assigned->cell_port == 9200,
                "admission stamps direct cell endpoint from projection registry");
    // D12 per-Base settlement routing: placement carries the M1 endpoint of the Base actually dialed at login
    // (directory-bearing domain; the cell settlement face uses it to dial 958 per player).
    TEST_ASSERT(assigned->base_host == "127.0.0.1" &&
                    assigned->base_port == lconfig.worldStoreM1Port,
                "admission stamps dialed base endpoint for settlement routing");

    // 8. Client sends CELL_CREATE_ENTITY -> gateway -> world -> cell creates entity.
    client.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn(1001), session_id)));
    TEST_ASSERT(wait_until(
                    [&] { return cell.resolveIntentPlayer(session_id) == 1001; },
                    8000),
                "cell spawned player entity");

    // Assert Base anchor Online + SessionBinding written (done by the gateway activation face).
    const auto avatar = base.store->findAvatar(1001);
    TEST_ASSERT(avatar != nullptr, "avatar loaded at base");
    TEST_ASSERT(avatar->state() == apollo::game::base::AvatarState::Online,
                "avatar online after chain");
    TEST_ASSERT(avatar->session_binding().is_bound(), "session binding written");
    TEST_ASSERT(avatar->session_binding().session_id == session_id,
                "binding carries gateway session id");
    TEST_ASSERT(avatar->session_binding().gateway_id == gconfig.gatewayId,
                "binding carries gateway process id");

    gateway.stop();
    cell.stop();
    world->stop();
    login.stop();
    return true;
}

// D10 case 1 (L125 multi-gateway identity batch): two gateways online in parallel (gatewayId 77/88),
// two clients logging in at the same time. The three gaps are exercised here:
//   1. Gateway M1 self_name is distinct per process ("gateway-77"/"gateway-88") — World's passive-side
//      peer slots no longer overwrite each other (with the old constant name the second gateway evicted the first).
//   2. Session/request id identity-domain bases are split (gateway_id<<32|1) — both gateways' first
//      session being id 1 is legal (cross-gateway identity = gateway_id + session_id); no overwriting.
//   3. World records session/request -> gateway peer per 932 inbound peer, routing downlinks/receipts
//      to the owning gateway (not a single-tenant gateway_link).
// Assertions: both sessions valid, each entity in AOI, each Base anchor bound to its own gateway.
bool login_chain_two_gateway_concurrent() {
    TemporaryDirectory files;

    // 1. base: PlayerStore M1 face + seed player1/player2.
    StoreHost base(base_store_config(files.path), 0, 0, 0, 0);
    TEST_ASSERT(base.store->m1_listen_port() != 0, "base face did not listen");
    TEST_ASSERT(base.store->adoptPlayer(1001, "", 0, 0, 2), "seed player 1001 profile");
    TEST_ASSERT(base.store->adoptPlayer(1002, "", 0, 0, 2), "seed player 1002 profile");

    // 2. login: admission face + base client face + built-in OnlineDirectory.
    auto lconfig = login_config();
    lconfig.worldStoreM1Host = "127.0.0.1";
    lconfig.worldStoreM1Port = base.store->m1_listen_port();
    login::LoginServer login(lconfig);
    login.start();
    TEST_ASSERT(login.admissionPort() != 0, "login admission face up");
    TEST_ASSERT(login.onlineDirectory() != nullptr, "login online directory up");
    TEST_ASSERT(wait_until([&] { return login.baseActivationReady(); }, 3000),
                "login base activation link up");

    // 3. world + cell: management face + cell registration client (both gateways share the same world/cell).
    world_app::WorldAppConfig wconfig;
    wconfig.worldId = 1;
    wconfig.host = "127.0.0.1";
    wconfig.m1Port = 0;
    wconfig.m1RouteJson = kRouteJson;
    wconfig.tickRateMs = 20;
    auto world = std::make_unique<world_app::WorldApp>(wconfig);
    world->start();
    TEST_ASSERT(world->isRunning(), "world starts");
    cell_test::CellHost cell;
    cell.config = wconfig;
    TEST_ASSERT(cell.start(world->m1Link().listenPort(), 21, 0, &world->m1Link()),
                "cell host starts");
    cell.set_world_link(&world->m1Link());
    cell.pump_until_registered();
    TEST_ASSERT(cell.registered(), "cell registered with world");

    // Layout/route generation projection (same as the single-gateway case): both players land in (world=1, space=1, cell=21).
    login::SpacePositionProjection proj;
    proj.world_id = 1;
    proj.space_id = 1;
    proj.cell_id = 21;
    proj.assignment_version = 5;
    proj.topology_version = 71;
    proj.management_epoch = 3;
    proj.ready = true;
    proj.cell_host = "10.0.0.9";
    proj.cell_port = 9200;
    TEST_ASSERT(login.positionProjectionRegistry()->apply_projection(proj, 0) ==
                    login::ProjectionVerdict::kApplied,
                "projection injected before login");

    // 4. Two gateways (gatewayId 77/88): each with login admission + base activation + world M1.
    auto g1config = gateway_config(world->m1Link().listenPort(),
                                   login.admissionPort(), base.store->m1_listen_port(), 77);
    auto g2config = gateway_config(world->m1Link().listenPort(),
                                   login.admissionPort(), base.store->m1_listen_port(), 88);
    gateway::GatewayServer g1(g1config);
    gateway::GatewayServer g2(g2config);
    g1.start();
    g2.start();

    // 5. Two clients each connect to their own gateway -> PING creates sessions.
    TcpTestClient c1;
    TcpTestClient c2;
    TEST_ASSERT(c1.connect("127.0.0.1", g1config.port), "client1 connects to g1");
    TEST_ASSERT(c2.connect("127.0.0.1", g2config.port), "client2 connects to g2");
    protocol::Ping ping;
    ping.timestamp = 1;
    c1.sendAll(frame_bytes(1, 0, protocol::MessageCodec::encode(ping, 0)));
    std::vector<std::uint8_t> reply1;
    TEST_ASSERT(c1.recvLinkFrame(reply1), "ping pong received on g1");
    const auto session1 = header_of(reply1).sessionId;
    c2.sendAll(frame_bytes(1, 0, protocol::MessageCodec::encode(ping, 0)));
    std::vector<std::uint8_t> reply2;
    TEST_ASSERT(c2.recvLinkFrame(reply2), "ping pong received on g2");
    const auto session2 = header_of(reply2).sessionId;
    TEST_ASSERT(session1 != 0 && session2 != 0, "both gateway sessions created");
    // Identity-domain bases are split: session ids carry the gateway identity domain (gateway_id<<32), so they cannot collide across gateways.
    TEST_ASSERT(session1 != session2, "sessions across gateways are distinct");

    // 6. Login side authenticates and issues two tickets (player1 -> 1001, player2 -> 1002).
    protocol::LoginRequest loginReq1;
    loginReq1.username = "player1";
    loginReq1.password = "pass1";
    const auto loginResp1 = login.dispatchRequest(
        protocol::MessageCodec::encode(loginReq1, 0));
    TEST_ASSERT(loginResp1.size() > sizeof(protocol::MessageHeader), "login1 response");
    protocol::LoginResponse parsedLogin1;
    protocol::MessageCodec::decodeBody(
        std::vector<std::uint8_t>(loginResp1.begin() + sizeof(protocol::MessageHeader),
                                  loginResp1.end()), parsedLogin1);
    TEST_ASSERT(parsedLogin1.success && parsedLogin1.playerId == 1001,
                "login1 accepted for 1001");
    protocol::LoginRequest loginReq2;
    loginReq2.username = "player2";
    loginReq2.password = "pass2";
    const auto loginResp2 = login.dispatchRequest(
        protocol::MessageCodec::encode(loginReq2, 0));
    TEST_ASSERT(loginResp2.size() > sizeof(protocol::MessageHeader), "login2 response");
    protocol::LoginResponse parsedLogin2;
    protocol::MessageCodec::decodeBody(
        std::vector<std::uint8_t>(loginResp2.begin() + sizeof(protocol::MessageHeader),
                                  loginResp2.end()), parsedLogin2);
    TEST_ASSERT(parsedLogin2.success && parsedLogin2.playerId == 1002,
                "login2 accepted for 1002");
    TEST_ASSERT(!parsedLogin1.loginTicket.empty() && !parsedLogin2.loginTicket.empty(),
                "both login tickets issued");

    // 7. Both gateways admit in parallel (each via real login M1 validation + base activation + directory World admission).
    TEST_ASSERT(wait_until([&] { return g1.baseActivationReady(); }, 3000),
                "g1 base activation link up");
    TEST_ASSERT(wait_until([&] { return g2.baseActivationReady(); }, 3000),
                "g2 base activation link up");
    TEST_ASSERT(g1.authenticateSession(session1, 1001, parsedLogin1.loginTicket),
                "g1 auth accepted for 1001");
    TEST_ASSERT(g2.authenticateSession(session2, 1002, parsedLogin2.loginTicket),
                "g2 auth accepted for 1002");
    const auto assigned1 = login.onlineDirectory()->resolveWorldAssignment(1001);
    const auto assigned2 = login.onlineDirectory()->resolveWorldAssignment(1002);
    TEST_ASSERT(assigned1.has_value() && assigned2.has_value(), "both assignments recorded");
    TEST_ASSERT(assigned1->topology_version == 71 && assigned1->route_version == 5,
                "assignment1 stamps layout/route epoch");
    TEST_ASSERT(assigned2->topology_version == 71 && assigned2->route_version == 5,
                "assignment2 stamps layout/route epoch");

    // 8. Each client sends CELL_CREATE_ENTITY -> its own gateway -> world -> cell.
    c1.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn(1001), session1)));
    c2.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn(1002), session2)));
    // No overwriting: each session resolves to its own player (with the old single-key slot, sessions 1/2 collided).
    TEST_ASSERT(wait_until(
                    [&] { return cell.resolveIntentPlayer(session1) == 1001; }, 8000),
                "cell spawned player 1001 (g1 session)");
    TEST_ASSERT(wait_until(
                    [&] { return cell.resolveIntentPlayer(session2) == 1002; }, 8000),
                "cell spawned player 1002 (g2 session)");

    // 9. Each Base anchor Online + each bound to its own gateway.
    const auto avatar1 = base.store->findAvatar(1001);
    const auto avatar2 = base.store->findAvatar(1002);
    TEST_ASSERT(avatar1 != nullptr && avatar2 != nullptr, "both avatars loaded at base");
    TEST_ASSERT(avatar1->state() == apollo::game::base::AvatarState::Online &&
                avatar2->state() == apollo::game::base::AvatarState::Online,
                "both avatars online after chain");
    TEST_ASSERT(avatar1->session_binding().is_bound() &&
                avatar2->session_binding().is_bound(),
                "both session bindings written");
    TEST_ASSERT(avatar1->session_binding().session_id == session1 &&
                avatar1->session_binding().gateway_id == 77,
                "binding1 carries g1 session/gateway id");
    TEST_ASSERT(avatar2->session_binding().session_id == session2 &&
                avatar2->session_binding().gateway_id == 88,
                "binding2 carries g2 session/gateway id");

    g1.stop();
    g2.stop();
    cell.stop();
    world->stop();
    login.stop();
    return true;
}

// ---- D14 #4 remote destroy receipt (L134 two-cell reclaim confirmation batch) ----
// World management-face raw-frame client (963 cell_retire_request -> 966 reply; 970
// space_create_request -> 971 reply, L134 dynamic-create assignment path batch): release is only
// triggered on expiry/scale-down paths, and dynamic creation only on a real 970 command (World state
// has a single writer on the M1 pump thread — no direct beginCellRetire/mint calls). Self-pumped thread,
// with 966/971 accounted by request_id.
struct WorldControlClient {
    // 971 reply face (request_id -> {space_id, cell_id, code}).
    struct SpaceCreateReplyView {
        std::uint64_t space_id = 0;
        std::uint64_t cell_id = 0;
        std::int32_t code = -1;
    };
    std::unique_ptr<netlink::RouteTable> table;
    std::unique_ptr<netlink::LinkManager> manager;
    std::atomic<bool> running{false};
    std::thread pump;
    std::mutex replies_mutex;
    std::map<std::uint64_t, bool> retire_accepted;  // request_id → accepted
    std::map<std::uint64_t, SpaceCreateReplyView> space_create_replies;

    bool start(std::uint16_t world_port) {
        table = std::make_unique<netlink::RouteTable>();
        std::ifstream in(kRouteJson, std::ios::binary);
        if (!in) {
            return false;
        }
        std::ostringstream buffer;
        buffer << in.rdbuf();
        if (!netlink::load_route_table_json(buffer.str(), *table)) {
            return false;
        }
        netlink::LinkManagerConfig mc;
        mc.self_name = "e2e-control";
        mc.route_version = netlink::route_version_from_hash(table->schema_hash());
        manager = std::make_unique<netlink::LinkManager>(mc);
        netlink::EndpointConfig ep;
        ep.name = "world";
        ep.host = "127.0.0.1";
        ep.port = world_port;
        ep.role = netlink::EndpointRole::kActive;
        if (!manager->add_endpoint(ep)) {
            return false;
        }
        auto& dispatcher = manager->link("world")->dispatcher();
        dispatcher.set_route_table(table.get());
        dispatcher.allow_domain("internal");
        dispatcher.set_handler(
            id_of(MsgId::cell_retire_reply),
            [this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
                std::vector<wire::FieldValue> fields;
                if (!wire::decode_payload(id_of(MsgId::cell_retire_reply), data, size,
                                          fields)
                    || fields.size() != 6) {
                    return;
                }
                const auto request_id =
                    static_cast<std::uint64_t>(fields[0].integer);
                std::lock_guard<std::mutex> lock(replies_mutex);
                retire_accepted[request_id] = fields[1].integer != 0;
            });
        dispatcher.set_handler(
            id_of(MsgId::space_create_reply),
            [this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
                std::vector<wire::FieldValue> fields;
                if (!wire::decode_payload(id_of(MsgId::space_create_reply), data, size,
                                          fields)
                    || fields.size() != 4) {
                    return;
                }
                const auto request_id =
                    static_cast<std::uint64_t>(fields[0].integer);
                SpaceCreateReplyView view;
                view.space_id = static_cast<std::uint64_t>(fields[1].integer);
                view.cell_id = static_cast<std::uint64_t>(fields[2].integer);
                view.code = static_cast<std::int32_t>(fields[3].integer);
                std::lock_guard<std::mutex> lock(replies_mutex);
                space_create_replies[request_id] = view;
            });
        running.store(true, std::memory_order_release);
        pump = std::thread([this] {
            const auto now_ms = [] {
                return static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
            };
            while (running.load(std::memory_order_acquire)) {
                manager->pump(now_ms());
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        });
        return true;
    }

    bool wait_up() const {
        for (int i = 0; i < 3000; i += 2) {
            if (manager != nullptr
                && manager->link("world")->state() == netlink::LinkState::kUp) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return false;
    }

    bool send_retire(std::uint64_t request_id, std::int32_t op,
                     std::uint64_t cell_id) {
        auto* link = manager ? manager->link("world") : nullptr;
        if (link == nullptr) {
            return false;
        }
        std::vector<wire::FieldValue> f(3);
        f[0].integer = static_cast<std::int64_t>(request_id);
        f[1].integer = op;
        f[2].integer = static_cast<std::int64_t>(cell_id);
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(id_of(MsgId::cell_retire_request), f, payload)) {
            return false;
        }
        link->send(id_of(MsgId::cell_retire_request), payload.data(), payload.size(),
                   netlink::SendClass::kReliable);
        return true;
    }

    bool accepted(std::uint64_t request_id) {
        std::lock_guard<std::mutex> lock(replies_mutex);
        return retire_accepted.count(request_id) != 0;
    }

    bool send_space_create(std::uint64_t request_id, std::uint64_t cell_id) {
        auto* link = manager ? manager->link("world") : nullptr;
        if (link == nullptr) {
            return false;
        }
        std::vector<wire::FieldValue> f(2);
        f[0].integer = static_cast<std::int64_t>(request_id);
        f[1].integer = static_cast<std::int64_t>(cell_id);
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(id_of(MsgId::space_create_request), f, payload)) {
            return false;
        }
        link->send(id_of(MsgId::space_create_request), payload.data(), payload.size(),
                   netlink::SendClass::kReliable);
        return true;
    }

    bool space_create_done(std::uint64_t request_id) {
        std::lock_guard<std::mutex> lock(replies_mutex);
        return space_create_replies.count(request_id) != 0;
    }

    // Null pointer = no reply received for that request_id (caller waits on space_create_done first).
    const SpaceCreateReplyView* space_create_reply(std::uint64_t request_id) {
        std::lock_guard<std::mutex> lock(replies_mutex);
        const auto it = space_create_replies.find(request_id);
        return it != space_create_replies.end() ? &it->second : nullptr;
    }

    void stop() {
        if (!running.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        if (pump.joinable()) {
            pump.join();
        }
        manager.reset();
        table.reset();
    }
};

// D14 real multi-cell assignment batch (L134 first slice): deterministic space partitioning and
// routing isolation across two cells on the real chain — two real CellApps (cell-21 declares capability
// 0x1, cell-22 declares 0x2) register via 960/961; World assignSpaces {501:0x1, 503:0x2} decides ownership
// by full capability-bit coverage (not first-ready-takes-all — an unqualified cell is not placed on a Space
// lacking its capability just to fill a slot). Gateway routes by the player's directory placement space to
// the owning cell; the other cell receives nothing (no cross-cell misrouting).
// Assertions: 501 -> cell-21, 503 -> cell-22 (World authoritative assignment table); player 1001 input
// reaches cell-21 and 1002 reaches cell-22; cell-21 has no 1002 and cell-22 no 1001 (isolation);
// both players' Base anchors stay Online (single-cell simulation unaffected, D14 #5).
bool login_chain_two_cell_space_routing() {
    TemporaryDirectory files;

    // 1. base: PlayerStore M1 face + seed player1/player2.
    StoreHost base(base_store_config(files.path), 0, 0, 0, 0);
    TEST_ASSERT(base.store->m1_listen_port() != 0, "base face did not listen");
    TEST_ASSERT(base.store->adoptPlayer(1001, "", 0, 0, 2), "seed player 1001 profile");
    TEST_ASSERT(base.store->adoptPlayer(1002, "", 0, 0, 2), "seed player 1002 profile");

    // 2. login: admission face + base client face + built-in OnlineDirectory.
    // (Player 1001 lands in 501; this test overwrites 1002's directory placement with 503 — D14 scenario
    // premise: "player enters a designated Space". The global login initialSpaceId is only a placement
    // default; the directory is authoritative for World admission and placement is per-player).
    auto lconfig = login_config();
    lconfig.initialSpaceId = 501;
    lconfig.worldStoreM1Host = "127.0.0.1";
    lconfig.worldStoreM1Port = base.store->m1_listen_port();
    login::LoginServer login(lconfig);
    login.start();
    TEST_ASSERT(login.admissionPort() != 0, "login admission face up");
    TEST_ASSERT(login.onlineDirectory() != nullptr, "login online directory up");
    TEST_ASSERT(wait_until([&] { return login.baseActivationReady(); }, 3000),
                "login base activation link up");

    // 3. world: Space assignment pool partitions deterministically by capability bits (501 needs 0x1, 503 needs 0x2).
    world_app::WorldAppConfig wconfig;
    wconfig.worldId = 1;
    wconfig.host = "127.0.0.1";
    wconfig.m1Port = 0;
    wconfig.m1RouteJson = kRouteJson;
    wconfig.tickRateMs = 20;
    // The pool includes 502 (needs 0x1 -> owned by cell-21 like 501, for D15's explicit-transfer "two Spaces
    // in one cell" placement) and a temporary Instance 504:instance (needs 0x2; D14 design §2.2: "504 owned by cell-22")
    wconfig.assignSpaces = {{501, 0x1}, {502, 0x1}, {503, 0x2}, {504, 0x2}};
    auto world = std::make_unique<world_app::WorldApp>(wconfig);
    world->start();
    TEST_ASSERT(world->isRunning(), "world starts");

    // 4. Two cells register (cell-21 declares 0x1, cell-22 declares 0x2) -> World assigns by capability.
    cell_test::CellHost cell21;
    cell21.config = wconfig;
    cell21.config.declaredCapabilities = 0x1;
    TEST_ASSERT(cell21.start(world->m1Link().listenPort(), 21, 0, &world->m1Link()),
                "cell-21 host starts");
    cell21.set_world_link(&world->m1Link());
    cell21.pump_until_registered();
    TEST_ASSERT(cell21.registered(), "cell-21 registered with world");

    cell_test::CellHost cell22;
    cell22.config = wconfig;
    cell22.config.declaredCapabilities = 0x2;
    TEST_ASSERT(cell22.start(world->m1Link().listenPort(), 22, 0, &world->m1Link()),
                "cell-22 host starts");
    cell22.set_world_link(&world->m1Link());
    cell22.pump_until_registered();
    TEST_ASSERT(cell22.registered(), "cell-22 registered with world");

    // 5. Authoritative ownership: 501/502 -> cell-21, 503/504 -> cell-22 (decided by capability bits, not
    // first-ready-takes-all — cell-21 lacks 0x2 so it gets no 503/504; cell-22 lacks 0x1 so no 501/502).
    TEST_ASSERT(wait_until([&] {
                    const auto* a501 = world->find_space_assignment(501);
                    const auto* a502 = world->find_space_assignment(502);
                    const auto* a503 = world->find_space_assignment(503);
                    const auto* a504 = world->find_space_assignment(504);
                    return a501 != nullptr && a501->cell_id == 21
                           && a502 != nullptr && a502->cell_id == 21
                           && a503 != nullptr && a503->cell_id == 22
                           && a504 != nullptr && a504->cell_id == 22;
                }, 5000),
                "world assigns 501/502->21 and 503/504->22 by capability");

    // 6. Login registry projection (L120 established injection contract: World does not dial this login's 968
    // directly; endpoints come from each cell's real M1 listen endpoint — same source as L122).
    const auto inject = [&](std::uint64_t space_id, std::uint64_t cell_id,
                            std::uint16_t port) {
        login::SpacePositionProjection proj;
        proj.world_id = 1;
        proj.space_id = space_id;
        proj.cell_id = cell_id;
        proj.assignment_version = 5;
        proj.topology_version = 71;
        proj.management_epoch = 3;
        proj.ready = true;
        proj.cell_host = "127.0.0.1";
        proj.cell_port = port;
        return login.positionProjectionRegistry()->apply_projection(proj, 0)
               == login::ProjectionVerdict::kApplied;
    };
    TEST_ASSERT(inject(501, 21, cell21.listen_port()), "501 projection injected");
    TEST_ASSERT(inject(503, 22, cell22.listen_port()), "503 projection injected");

    // 7. gateway: all three faces wired — login admission + base activation + world M1 — plus the directory M1 route face.
    // directoryM1Port must connect to the built-in OnlineDirectory's M1 control face of login
    // (read the real endpoint via listenPort) — leaving it at 0 means no route client is assembled, so the
    // gateway's first-intent lazy resolution fetchRouteSnapshot yields nullopt -> buildDefaultRoute() space 0,
    // and real per-player-space routing (D14 #1/#2) degrades to a first-ready backstop and becomes inaccurate.
    auto gconfig = gateway_config(world->m1Link().listenPort(),
                                  login.admissionPort(), base.store->m1_listen_port());
    gconfig.directoryM1Host = "127.0.0.1";
    gconfig.directoryM1Port = login.onlineDirectory()->listenPort();
    TEST_ASSERT(gconfig.directoryM1Port != 0, "gateway route client wired to directory");
    gateway::GatewayServer gateway(gconfig);
    gateway.start();

    // 8. Two clients connect to gateway -> PING creates sessions.
    TcpTestClient c1;
    TcpTestClient c2;
    TEST_ASSERT(c1.connect("127.0.0.1", gconfig.port), "client1 connects");
    TEST_ASSERT(c2.connect("127.0.0.1", gconfig.port), "client2 connects");
    protocol::Ping ping;
    ping.timestamp = 1;
    c1.sendAll(frame_bytes(1, 0, protocol::MessageCodec::encode(ping, 0)));
    std::vector<std::uint8_t> reply1;
    TEST_ASSERT(c1.recvLinkFrame(reply1), "ping pong received on c1");
    const auto session1 = header_of(reply1).sessionId;
    c2.sendAll(frame_bytes(1, 0, protocol::MessageCodec::encode(ping, 0)));
    std::vector<std::uint8_t> reply2;
    TEST_ASSERT(c2.recvLinkFrame(reply2), "ping pong received on c2");
    const auto session2 = header_of(reply2).sessionId;
    TEST_ASSERT(session1 != 0 && session2 != 0, "both gateway sessions created");

    // 9. Login side authenticates and issues two tickets (player1 -> 1001, player2 -> 1002).
    protocol::LoginRequest loginReq1;
    loginReq1.username = "player1";
    loginReq1.password = "pass1";
    const auto loginResp1 = login.dispatchRequest(
        protocol::MessageCodec::encode(loginReq1, 0));
    TEST_ASSERT(loginResp1.size() > sizeof(protocol::MessageHeader), "login1 response");
    protocol::LoginResponse parsedLogin1;
    protocol::MessageCodec::decodeBody(
        std::vector<std::uint8_t>(loginResp1.begin() + sizeof(protocol::MessageHeader),
                                  loginResp1.end()), parsedLogin1);
    TEST_ASSERT(parsedLogin1.success && parsedLogin1.playerId == 1001,
                "login1 accepted for 1001");
    protocol::LoginRequest loginReq2;
    loginReq2.username = "player2";
    loginReq2.password = "pass2";
    const auto loginResp2 = login.dispatchRequest(
        protocol::MessageCodec::encode(loginReq2, 0));
    TEST_ASSERT(loginResp2.size() > sizeof(protocol::MessageHeader), "login2 response");
    protocol::LoginResponse parsedLogin2;
    protocol::MessageCodec::decodeBody(
        std::vector<std::uint8_t>(loginResp2.begin() + sizeof(protocol::MessageHeader),
                                  loginResp2.end()), parsedLogin2);
    TEST_ASSERT(parsedLogin2.success && parsedLogin2.playerId == 1002,
                "login2 accepted for 1002");
    TEST_ASSERT(!parsedLogin1.loginTicket.empty() && !parsedLogin2.loginTicket.empty(),
                "both login tickets issued");

    // 10. Overwrite player 1002's directory placement with 503 (D14 scenario premise: "player enters a designated
    // Space" — the global login initialSpaceId only gives 1001's 501). The overwrite must happen before 1002's
    // first simulated input — the gateway's ensureRouteSnapshot lazy resolution (first world intent) then picks 503.
    // No cell_id is set: the login flow's placement does not stamp cell_id either; routing is decided by authoritative
    // space ownership (space_id -> owning cell), which is what this test verifies.
    auto a2 = login.onlineDirectory()->resolveWorldAssignment(1002);
    TEST_ASSERT(a2.has_value(), "1002 assignment recorded");
    a2->space_id = 503;
    a2->cell_host = "127.0.0.1";
    a2->cell_port = cell22.listen_port();
    TEST_ASSERT(login.onlineDirectory()->assignWorld(1002, *a2),
                "1002 re-assigned to space 503");

    // 11. Gateway admission (real login M1 validation + base activation + directory World admission).
    TEST_ASSERT(wait_until([&] { return gateway.baseActivationReady(); }, 3000),
                "base activation link up");
    TEST_ASSERT(gateway.authenticateSession(session1, 1001, parsedLogin1.loginTicket),
                "g1 auth accepted for 1001");
    TEST_ASSERT(gateway.authenticateSession(session2, 1002, parsedLogin2.loginTicket),
                "g2 auth accepted for 1002");

    // 12. Placements go to their respective spaces: 1001 -> 501, 1002 -> 503 (directory is per-player, not global).
    const auto assigned1 = login.onlineDirectory()->resolveWorldAssignment(1001);
    const auto assigned2 = login.onlineDirectory()->resolveWorldAssignment(1002);
    TEST_ASSERT(assigned1.has_value() && assigned1->space_id == 501,
                "1001 assigned to space 501");
    TEST_ASSERT(assigned2.has_value() && assigned2->space_id == 503,
                "1002 assigned to space 503");

    // 13. Each client sends CELL_CREATE_ENTITY -> gateway -> world -> owning cell.
    // The placement space rides with the request (1001 -> 501, 1002 -> 503) — routing follows the directory
    // placement space (gateway -> World routes by space to the owning cell); the entity enters the owning
    // space's real scene (503 being occupied is the D14 #4 "occupied spaces are not destroyed" premise).
    c1.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn(1001, 501), session1)));
    c2.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn(1002, 503), session2)));

    // 14. Assert: 1001 reaches cell-21, 1002 reaches cell-22 (routing correct, D14 #1/#2).
    TEST_ASSERT(wait_until(
                    [&] { return cell21.resolveIntentPlayer(session1) == 1001; }, 8000),
                "cell-21 spawned player 1001");
    TEST_ASSERT(wait_until(
                    [&] { return cell22.resolveIntentPlayer(session2) == 1002; }, 8000),
                "cell-22 spawned player 1002");
    // 15. Cross-cell isolation: cell-21 has no 1002, cell-22 no 1001 (no misrouting, D14 #3).
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    TEST_ASSERT(cell21.resolveIntentPlayer(session2) == 0,
                "cell-21 did not receive 1002 (isolation)");
    TEST_ASSERT(cell22.resolveIntentPlayer(session1) == 0,
                "cell-22 did not receive 1001 (isolation)");

    // 16. Each player's Base anchor is Online (single-cell single-space simulation unaffected, D14 #5).
    const auto avatar1 = base.store->findAvatar(1001);
    const auto avatar2 = base.store->findAvatar(1002);
    TEST_ASSERT(avatar1 != nullptr && avatar2 != nullptr, "both avatars loaded at base");
    TEST_ASSERT(avatar1->state() == apollo::game::base::AvatarState::Online &&
                avatar2->state() == apollo::game::base::AvatarState::Online,
                "both avatars online after chain");

    // 17. D14 #4: release 504 -> cell-22 confirms remote destroy (destroy receipt, L134 two-cell reclaim
    // confirmation batch). The release is triggered by a real 963 scale-down command (World state single writer
    // on the M1 pump thread — no direct beginCellRetire): releaseCellSpaces -> 962 ready=0 revoke marker ->
    // cell-22 remove_space destroys 504 -> 969 cell_space_reclaim_done receipt -> World accounting is the
    // confirmation face. Occupied 503 (1002's avatar present) refuses destruction, keeps routing, and emits no
    // receipt — only 504 lands in the confirmation ledger (it is the vacated temporary Instance that is destroyed).
    WorldControlClient ctl;
    TEST_ASSERT(ctl.start(world->m1Link().listenPort()), "world control client up");
    TEST_ASSERT(ctl.wait_up(), "world control client linked");
    constexpr std::uint64_t kRetireReq = 4242;
    TEST_ASSERT(ctl.send_retire(kRetireReq, 1, 22), "retire begin frame sent");
    TEST_ASSERT(wait_until([&] { return ctl.accepted(kRetireReq); }, 5000),
                "world accepts retire begin for cell-22");
    TEST_ASSERT(wait_until([&] {
                    const auto* conf = world->find_reclaim_confirmation(504);
                    return conf != nullptr && conf->cell_id == 22;
                }, 8000),
                "cell-22 confirms remote destroy of released 504");
    TEST_ASSERT(world->find_reclaim_confirmation(503) == nullptr,
                "occupied 503 not destroyed (no receipt)");

    // 18. D15 explicit space-change real-chain verification (L135): leave-and-rebuild transfer between two Spaces
    // on the same cell (501/502 both owned by cell-21) — a real client sends cell_cross_border via
    // gateway -> World -> cell-21; scene_transfer runs prepare -> begin -> detach -> attach -> complete
    // (Avatar rebuilt on leave, volatile state not carried over), moving 1001 from 501's scene to 502's scene.
    // Failure path: target Space not routed by this cell (503 belongs to cell-22) -> prepare explicitly rejects
    // (no silent in-place move), and 1001 stays in 502. Observation uses CellHost's kernel-thread sampling
    // publication face (scene table single writer = kernel thread).
    cell21.observe_player_space(1001);
    TEST_ASSERT(wait_until([&] { return cell21.observed_space() == 501; }, 5000),
                "1001 observed in 501 before explicit change");
    protocol::CellCrossBorder xborder;
    xborder.entityId = 0;  // session present -> player id resolved from session (entity id only looked up if absent)
    xborder.fromSpace = 501;
    xborder.toSpace = 502;
    xborder.position = protocol::Position(10.f, 0.f, 10.f);
    c1.sendAll(frame_bytes(3, 0,
        protocol::MessageCodec::encode(xborder, session1)));
    TEST_ASSERT(wait_until([&] { return cell21.observed_space() == 502; }, 8000),
                "explicit change moved 1001 from 501 to 502 (real link)");
    // Failure path: target 503 belongs to cell-22 (not routed by this cell) -> reject, 1001 stays in 502.
    protocol::CellCrossBorder rejected;
    rejected.entityId = 0;
    rejected.fromSpace = 502;
    rejected.toSpace = 503;
    rejected.position = protocol::Position(10.f, 0.f, 10.f);
    c1.sendAll(frame_bytes(4, 0,
        protocol::MessageCodec::encode(rejected, session1)));
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    TEST_ASSERT(cell21.observed_space() == 502,
                "transfer to space owned by another cell rejected (stays in 502)");

    // 19. L134 dynamic-create assignment path (still pending batch): non-static-pool assignment — a real 970
    // command makes World mint a space_id (monotonic counter avoiding static pool 501-504 -> first mint 505)
    // and assign it to cell-21 (962 pushed after the write-ahead journal; the cell applies the assignment and
    // creates the scene). A target on cell-22, already scaled down (retire intent set in step 17, not cancelled),
    // is refused (code 1, no mint, no assignment). Observed: World authoritative table holds ownership 21 +
    // cell-21 actually creates the scene (hosts_space) + cell-22 does not host it (isolation).
    constexpr std::uint64_t kCreateOkReq = 4301;
    constexpr std::uint64_t kCreateRefusedReq = 4302;
    TEST_ASSERT(ctl.send_space_create(kCreateOkReq, 21),
                "space create (cell-21) frame sent");
    TEST_ASSERT(ctl.send_space_create(kCreateRefusedReq, 22),
                "space create (retired cell-22) frame sent");
    TEST_ASSERT(wait_until([&] {
                    return ctl.space_create_done(kCreateOkReq)
                           && ctl.space_create_done(kCreateRefusedReq);
                }, 5000),
                "space create replies received");
    const auto ok_reply = ctl.space_create_reply(kCreateOkReq);
    TEST_ASSERT(ok_reply != nullptr && ok_reply->code == 0 && ok_reply->space_id != 0
                    && ok_reply->cell_id == 21,
                "dynamic create minted a space owned by cell-21 (code 0)");
    const auto refused = ctl.space_create_reply(kCreateRefusedReq);
    TEST_ASSERT(refused != nullptr && refused->code == 1 && refused->space_id == 0,
                "retired cell target refused (code 1, no mint)");
    TEST_ASSERT(ok_reply->space_id != 501 && ok_reply->space_id != 502
                    && ok_reply->space_id != 503 && ok_reply->space_id != 504,
                "minted space id outside static pool");
    const auto* dyn = world->find_space_assignment(ok_reply->space_id);
    TEST_ASSERT(dyn != nullptr && dyn->cell_id == 21 && dyn->version == 1,
                "world authoritative assignment holds minted space");
    // Scene table single writer = kernel thread: host observation goes through post_tick sampling published
    // atomically (the test thread never reads the scene table directly).
    cell21.watch_hosts_space(ok_reply->space_id);
    cell22.watch_hosts_space(ok_reply->space_id);
    TEST_ASSERT(wait_until([&] { return cell21.watched_hosts_space(); }, 5000),
                "cell-21 created scene for minted space (962 applied)");
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    TEST_ASSERT(!cell22.watched_hosts_space(),
                "cell-22 does not host minted space (isolation)");
    ctl.stop();

    gateway.stop();
    cell21.stop();
    cell22.stop();
    world->stop();
    login.stop();
    return true;
}

// D20 §2.1 full natural-drain loop drill on the real chain (L150 first slice): scale-down intent ->
// occupied Spaces drain naturally as activity ends (cell side cancels them tick by tick) -> reclaim confirmation;
// cancel scale-down -> re-claim eligibility restored (962 ready=1 self-reclaim rebuild + 970 dynamic mint unlocked);
// cell exits without notice -> heartbeat expiry sweep returns leftovers to the pool (healthy cells unharmed).
// Everything goes over real wire messages (963/966 scale-down commands, 962 assignment/revocation, 969 reclaim
// receipts, 970/971 dynamic mint); World state has a single writer on the M1 pump thread with no direct internal
// calls; cell kernel-state observation uses the post_tick sampling publication face.
bool login_chain_cell_natural_drain_cycle() {
    TemporaryDirectory files;

    // 1. base + login + world + two cells (same skeleton as the D14 two-cell case; only one occupant, 1002).
    // World expiry window 3000ms: CellHost heartbeat 500ms; a healthy cell refreshes 6 times inside the window
    // and is not harmed; a cell that exits for more than one window is swept out.
    StoreHost base(base_store_config(files.path), 0, 0, 0, 0);
    TEST_ASSERT(base.store->m1_listen_port() != 0, "base face did not listen");
    TEST_ASSERT(base.store->adoptPlayer(1002, "", 0, 0, 2), "seed player 1002 profile");

    auto lconfig = login_config();
    lconfig.initialSpaceId = 501;
    lconfig.worldStoreM1Host = "127.0.0.1";
    lconfig.worldStoreM1Port = base.store->m1_listen_port();
    login::LoginServer login(lconfig);
    login.start();
    TEST_ASSERT(login.admissionPort() != 0, "login admission face up");
    TEST_ASSERT(login.onlineDirectory() != nullptr, "login online directory up");
    TEST_ASSERT(wait_until([&] { return login.baseActivationReady(); }, 3000),
                "login base activation link up");

    world_app::WorldAppConfig wconfig;
    wconfig.worldId = 1;
    wconfig.host = "127.0.0.1";
    wconfig.m1Port = 0;
    wconfig.m1RouteJson = kRouteJson;
    wconfig.tickRateMs = 20;
    wconfig.cellExpiryMs = 3000;  // short window for this drill (default 30000 would slow the exit slice)
    wconfig.assignSpaces = {{501, 0x1}, {502, 0x1}, {503, 0x2}, {504, 0x2}};
    auto world = std::make_unique<world_app::WorldApp>(wconfig);
    world->start();
    TEST_ASSERT(world->isRunning(), "world starts");

    cell_test::CellHost cell21;
    cell21.config = wconfig;
    cell21.config.declaredCapabilities = 0x1;
    TEST_ASSERT(cell21.start(world->m1Link().listenPort(), 21, 0, &world->m1Link()),
                "cell-21 host starts");
    cell21.set_world_link(&world->m1Link());
    cell21.pump_until_registered();
    TEST_ASSERT(cell21.registered(), "cell-21 registered with world");

    cell_test::CellHost cell22;
    cell22.config = wconfig;
    cell22.config.declaredCapabilities = 0x2;
    TEST_ASSERT(cell22.start(world->m1Link().listenPort(), 22, 0, &world->m1Link()),
                "cell-22 host starts");
    cell22.set_world_link(&world->m1Link());
    cell22.pump_until_registered();
    TEST_ASSERT(cell22.registered(), "cell-22 registered with world");

    TEST_ASSERT(wait_until([&] {
                    const auto* a503 = world->find_space_assignment(503);
                    const auto* a504 = world->find_space_assignment(504);
                    return a503 != nullptr && a503->cell_id == 22
                           && a504 != nullptr && a504->cell_id == 22;
                }, 5000),
                "world assigns 503/504->22 by capability");

    const auto inject = [&](std::uint64_t space_id, std::uint64_t cell_id,
                            std::uint16_t port) {
        login::SpacePositionProjection proj;
        proj.world_id = 1;
        proj.space_id = space_id;
        proj.cell_id = cell_id;
        proj.assignment_version = 5;
        proj.topology_version = 71;
        proj.management_epoch = 3;
        proj.ready = true;
        proj.cell_host = "127.0.0.1";
        proj.cell_port = port;
        return login.positionProjectionRegistry()->apply_projection(proj, 0)
               == login::ProjectionVerdict::kApplied;
    };
    TEST_ASSERT(inject(503, 22, cell22.listen_port()), "503 projection injected");

    auto gconfig = gateway_config(world->m1Link().listenPort(),
                                  login.admissionPort(), base.store->m1_listen_port());
    gconfig.directoryM1Host = "127.0.0.1";
    gconfig.directoryM1Port = login.onlineDirectory()->listenPort();
    gateway::GatewayServer gateway(gconfig);
    gateway.start();

    // 2. 1002 login chain: session -> authentication -> directory placement 503 -> gateway admission -> spawn occupancy.
    TcpTestClient c2;
    TEST_ASSERT(c2.connect("127.0.0.1", gconfig.port), "client2 connects");
    protocol::Ping ping;
    ping.timestamp = 1;
    c2.sendAll(frame_bytes(1, 0, protocol::MessageCodec::encode(ping, 0)));
    std::vector<std::uint8_t> reply2;
    TEST_ASSERT(c2.recvLinkFrame(reply2), "ping pong received on c2");
    const auto session2 = header_of(reply2).sessionId;
    TEST_ASSERT(session2 != 0, "gateway session created");

    protocol::LoginRequest loginReq2;
    loginReq2.username = "player2";
    loginReq2.password = "pass2";
    const auto loginResp2 = login.dispatchRequest(
        protocol::MessageCodec::encode(loginReq2, 0));
    TEST_ASSERT(loginResp2.size() > sizeof(protocol::MessageHeader), "login2 response");
    protocol::LoginResponse parsedLogin2;
    protocol::MessageCodec::decodeBody(
        std::vector<std::uint8_t>(loginResp2.begin() + sizeof(protocol::MessageHeader),
                                  loginResp2.end()), parsedLogin2);
    TEST_ASSERT(parsedLogin2.success && parsedLogin2.playerId == 1002
                    && !parsedLogin2.loginTicket.empty(),
                "login2 ticket issued for 1002");

    auto a2 = login.onlineDirectory()->resolveWorldAssignment(1002);
    TEST_ASSERT(a2.has_value(), "1002 assignment recorded");
    a2->space_id = 503;
    a2->cell_host = "127.0.0.1";
    a2->cell_port = cell22.listen_port();
    TEST_ASSERT(login.onlineDirectory()->assignWorld(1002, *a2),
                "1002 re-assigned to space 503");

    TEST_ASSERT(wait_until([&] { return gateway.baseActivationReady(); }, 3000),
                "base activation link up");
    TEST_ASSERT(gateway.authenticateSession(session2, 1002, parsedLogin2.loginTicket),
                "g2 auth accepted for 1002");
    c2.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn(1002, 503), session2)));
    TEST_ASSERT(wait_until(
                    [&] { return cell22.resolveIntentPlayer(session2) == 1002; }, 8000),
                "cell-22 spawned player 1002 (503 occupied)");

    // 3. Scale-down begins (963 op=1 -> 966): vacant 504 is destroyed immediately with a 969 receipt; occupied
    // 503 (1002 present) is refused destruction by the cell, keeps routing and emits no receipt — it enters
    // the pending-cancel table.
    WorldControlClient ctl;
    TEST_ASSERT(ctl.start(world->m1Link().listenPort()), "world control client up");
    TEST_ASSERT(ctl.wait_up(), "world control client linked");
    constexpr std::uint64_t kRetireBegin = 4342;
    TEST_ASSERT(ctl.send_retire(kRetireBegin, 1, 22), "retire begin frame sent");
    TEST_ASSERT(wait_until([&] { return ctl.accepted(kRetireBegin); }, 5000),
                "world accepts retire begin for cell-22");
    TEST_ASSERT(wait_until([&] {
                    const auto* conf = world->find_reclaim_confirmation(504);
                    return conf != nullptr && conf->cell_id == 22;
                }, 8000),
                "cell-22 confirms remote destroy of vacant 504");
    TEST_ASSERT(world->find_reclaim_confirmation(503) == nullptr,
                "occupied 503 not destroyed yet (no receipt)");

    // 4. 1002 leaves on the real chain (CELL_DESTROY_ENTITY via gateway -> World -> cell-22 detach: exits
    // scene/instance -> 503 becomes vacant) -> cell's pending-cancel table cancels 503 on the next tick ->
    // 969 receipt -> World confirms. The whole natural drain to zero involves no WorldDrain command.
    protocol::CellDestroyEntity destroyMsg;
    destroyMsg.entityId = 1002;
    c2.sendAll(frame_bytes(3, 0,
        protocol::MessageCodec::encode(destroyMsg, session2)));
    TEST_ASSERT(wait_until([&] {
                    const auto* conf = world->find_reclaim_confirmation(503);
                    return conf != nullptr && conf->cell_id == 22;
                }, 8000),
                "503 drains naturally after player leaves (969 received)");

    // 5. Cancel scale-down (963 op=2 -> 966): eligibility restored — 503/504 left in the pool by releaseCellSpaces
    // (owner=0) are self-reclaimed by the re-eligible cell-22 on the full-pool push (version +1); 962 ready=1 ->
    // cell rebuilds the scene; 970 dynamic mint is unlocked for cell-22 (the reverse of the earlier retire-intent
    // code-1 refusal).
    const auto* a503_before = world->find_space_assignment(503);
    TEST_ASSERT(a503_before != nullptr && a503_before->cell_id == 0,
                "503 sits in pool (owner 0) before cancel");
    const auto version_before = a503_before->version;
    constexpr std::uint64_t kRetireCancel = 4343;
    TEST_ASSERT(ctl.send_retire(kRetireCancel, 2, 22), "retire cancel frame sent");
    TEST_ASSERT(wait_until([&] { return ctl.accepted(kRetireCancel); }, 5000),
                "world accepts retire cancel for cell-22");
    cell22.watch_hosts_space(503);
    TEST_ASSERT(wait_until([&] {
                    const auto* a = world->find_space_assignment(503);
                    return a != nullptr && a->cell_id == 22 && a->version > version_before;
                }, 5000),
                "cell-22 re-claims 503 with bumped version after cancel");
    TEST_ASSERT(wait_until([&] { return cell22.watched_hosts_space(); }, 5000),
                "cell-22 recreated scene for 503 (962 ready=1 applied)");

    constexpr std::uint64_t kCreateOkReq = 4351;
    TEST_ASSERT(ctl.send_space_create(kCreateOkReq, 22),
                "space create (cell-22) frame sent");
    TEST_ASSERT(wait_until([&] { return ctl.space_create_done(kCreateOkReq); }, 5000),
                "space create reply received");
    const auto minted_reply = ctl.space_create_reply(kCreateOkReq);
    TEST_ASSERT(minted_reply != nullptr && minted_reply->code == 0
                    && minted_reply->space_id != 0 && minted_reply->cell_id == 22,
                "dynamic create allowed for recovered cell-22 (code 0)");
    const auto minted_id = minted_reply != nullptr ? minted_reply->space_id : 0;

    // 6. cell-22 exits without notice (host really stopped) -> heartbeat-expiry sweep (>3s without a 960) ->
    // registration removed + its remaining spaces returned to the pool (owner=0: 503/504/minted space; no
    // eligible 0x2 cell to claim them, so they stay in the pool); healthy cell-21 keeps heartbeating within
    // the window and is unharmed (501 still owned by 21).
    cell22.stop();
    TEST_ASSERT(wait_until([&] {
                    const auto* a503 = world->find_space_assignment(503);
                    const auto* a504 = world->find_space_assignment(504);
                    const auto* minted = world->find_space_assignment(minted_id);
                    return a503 != nullptr && a503->cell_id == 0
                           && a504 != nullptr && a504->cell_id == 0
                           && minted != nullptr && minted->cell_id == 0;
                }, 10000),
                "cell-22 expiry sweep releases owned spaces back to pool");
    const auto* a501 = world->find_space_assignment(501);
    TEST_ASSERT(a501 != nullptr && a501->cell_id == 21,
                "healthy cell-21 unaffected by expiry window");

    ctl.stop();
    gateway.stop();
    cell21.stop();
    world->stop();
    login.stop();
    return true;
}

#endif // !_WIN32

} // namespace

int main() {
#if defined(_WIN32)
    std::cout << "login chain e2e tests: SKIPPED (link tcp/m1 base posix only)\n";
    return 0;
#else
    const struct { const char* name; bool (*fn)(); } cases[] = {
        {"login_chain_creates_cell_entity", login_chain_creates_cell_entity},
        {"login_chain_two_gateway_concurrent", login_chain_two_gateway_concurrent},
        {"login_chain_two_cell_space_routing", login_chain_two_cell_space_routing},
        {"login_chain_cell_natural_drain_cycle", login_chain_cell_natural_drain_cycle},
    };
    int failed = 0;
    for (const auto& c : cases) {
        std::cout << "[RUN ] " << c.name << std::endl;
        if (!c.fn()) {
            ++failed;
            std::cerr << "[FAIL] " << c.name << std::endl;
        } else {
            std::cout << "[PASS] " << c.name << std::endl;
        }
    }
    if (failed == 0) {
        std::cout << "LoginChainE2eTests: all "
                  << (sizeof(cases) / sizeof(cases[0])) << " cases passed" << std::endl;
        return 0;
    }
    std::cout << "LoginChainE2eTests: " << failed << " case(s) failed" << std::endl;
    return 1;
#endif
}
