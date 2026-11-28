// Gateway server-initiated downlink test (L51 game WS/WSS -> downlink/broadcast/Lua consumption full chain):
// World 939 client_deliver -> Gateway sendToClient -> real client socket.
//
// Existing egress-level cases (world_drain/update_continuity) only use the ClientFace confluence point to prove
// downlink reaches egress — this batch walks the full game-frame/session/intent path from a real TCP/WS client:
// PING creates the session -> admission binds the player -> CELL_CREATE_ENTITY spawns the player entity ->
// PARTY_CREATE_REQUEST -> World pushes PARTY_RESULT back over M1 939 -> the gateway delivers it to the real socket
// addressed by session id. Coverage:
//   1. A plaintext TCP client receives a World-initiated push (frame header sessionId = this session id);
//   2. A WS client receives the same push (upgrade /game -> masked binary -> server binary);
//   3. Pushes are session-addressed: non-leader sessions never see PARTY_RESULT (multi-session isolation);
//   4. AOI move broadcasts reach only in-view sessions (frame headers re-addressed per viewer; zero frames out of view);
//   5. The same move broadcast reaches an in-view WS client (cross-transport);
//   6. Skill damage broadcast: zero-session-id headers re-addressed per viewer (combat delivery face);
//   7. Client message -> Lua contract route consumption -> world module attaching a push source (script-sourced frame loop);
//   8. Uplink duplicate/out-of-order rules: replay/stale frames gated out (zero frames in a negative window), gaps tolerated, zero sequence passes through.
// Downlink evidence comes from the wire-visible face (the client socket actually receives the full protocol frame), not logs or counters.
// Windows: the link TCP/TLS base is out of scope for the M1 batch, so the test body is a no-op.

#include "gateway/gateway_server.hpp"
#include "world_app/world_app.hpp"
#include "cell_host.hpp"
#include "online_directory/online_directory.hpp"
#include "player_store/business_wire.hpp"
#include "store_host.hpp"
#include "apollo/game/base/avatar_reward_sink.hpp"
#include "apollo/net/link/frame.hpp"
#include "apollo/net/ws/frame.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"
#include "apollo_contract.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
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
namespace protocol = apollo::protocol;
struct WorldEnd;
using world_app::WorldAppConfig;

#if !defined(_WIN32)

// Bare spinning flakes on macOS CI: the retry loop sleeps at least 2 ms per tick.
const auto kTick = std::chrono::milliseconds(2);

const char* kRouteJson = APOLLO_TEST_ROUTE_JSON;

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
        tv.tv_sec = 0;
        tv.tv_usec = 200000;  // 200 ms per-recv cap: downlink polling tick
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
        tv.tv_sec = 0;
        tv.tv_usec = 200000;  // 200 ms per-recv cap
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
    protocol::Ping ping;
    ping.timestamp = 777;
    return protocol::MessageCodec::encode(ping, session_id);
}

// Sequence-controlled protocol frame: rewrite the protocol header sequence of an encode product (the duplicate/out-of-order gate lives on the protocol header sequence;
// the link-layer frame number plays no part in the decision).
std::vector<std::uint8_t> with_sequence(const std::vector<std::uint8_t>& frame,
                                        std::uint64_t sequence) {
    auto header = protocol::MessageCodec::parseHeader(frame.data(), frame.size());
    header.sequence = sequence;
    auto out = protocol::MessageCodec::encodeHeader(header);
    out.insert(out.end(), frame.begin() + sizeof(protocol::MessageHeader), frame.end());
    return out;
}

protocol::MessageHeader header_of(const std::vector<std::uint8_t>& protocol_frame) {
    return protocol::MessageCodec::parseHeader(protocol_frame.data(), protocol_frame.size());
}

protocol::CellCreateEntity make_player_spawn(std::uint64_t player_id) {
    protocol::CellCreateEntity msg;
    msg.entityId = player_id;  // P0-2: player identity = the entity id of the creation request
    msg.entityType = protocol::EntityType::PLAYER;
    msg.spaceId = 0;  // default scene
    return msg;
}

// Player entity with an explicit landing position (AOI visibility is determined by the entry position: view_radius defaults to 20).
protocol::CellCreateEntity make_player_spawn_at(std::uint64_t player_id,
                                                float x, float y, float z) {
    auto msg = make_player_spawn(player_id);
    msg.position = {x, y, z};
    return msg;
}

protocol::CellEntityMove make_move(std::uint64_t entity_id, float x, float y, float z) {
    protocol::CellEntityMove msg;
    msg.entityId = entity_id;
    msg.oldPos = {0.0f, 0.0f, 0.0f};
    msg.newPos = {x, y, z};
    return msg;
}

// A received full protocol frame (session id + type + body); the source of truth for downlink assertions.
struct ProtocolFrame {
    std::uint64_t session_id;
    std::uint16_t type;
    std::vector<std::uint8_t> body;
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


// Receive frames from the TCP client until the target type/session matches (intermediate frames are recorded into the sink); false on timeout.
// The 200 ms per-recv timeout is the polling tick; the retry loop sleeps at least 2 ms per tick (macOS CI discipline).
bool wait_tcp_frame(TcpTestClient& client, std::uint16_t want_type,
                    std::uint64_t want_session, ProtocolFrame& out,
                    std::vector<ProtocolFrame>& sink, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        std::vector<std::uint8_t> payload;
        if (client.recvLinkFrame(payload)) {
            const auto h = header_of(payload);
            ProtocolFrame f{h.sessionId, h.type,
                            {payload.begin() + sizeof(protocol::MessageHeader),
                             payload.end()}};
            if (f.type == want_type && f.session_id == want_session) {
                out = std::move(f);
                return true;
            }
            sink.push_back(std::move(f));
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(kTick);
    }
}

// Receive frames from the WS client until the target type/session matches (skipping control and heterogeneous frames); false on timeout.
bool wait_ws_frame(WsTestClient& ws, std::uint16_t want_type,
                   std::uint64_t want_session, ProtocolFrame& out,
                   std::vector<ProtocolFrame>& sink, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        std::uint8_t opcode = 0;
        std::vector<std::uint8_t> payload;
        if (ws.recvWsFrame(opcode, payload)) {
            if (opcode != static_cast<std::uint8_t>(ws::OpCode::kBinary)) {
                continue;  // Control frames (ping/pong/close) never enter the assertion face
            }
            netlink::FrameParser parser;
            const auto outcome = parser.feed(payload);
            if (outcome.fatal || outcome.frames.empty()) {
                continue;
            }
            const auto& link_frame = outcome.frames[0].payload;
            const auto h = header_of(link_frame);
            ProtocolFrame f{h.sessionId, h.type,
                            {link_frame.begin() + sizeof(protocol::MessageHeader),
                             link_frame.end()}};
            if (f.type == want_type && f.session_id == want_session) {
                out = std::move(f);
                return true;
            }
            sink.push_back(std::move(f));
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(kTick);
    }
}

// ---- Server shell ----

struct TemporaryDirectory {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("apollo-gateway-push-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ~TemporaryDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

// WorldApp (m1Port 0 is kernel-assigned; the profile host has moved to base, so this face is untouched).
struct WorldEnd {
    TemporaryDirectory files;
    WorldAppConfig config;
    std::unique_ptr<world_app::WorldApp> world;
    std::unique_ptr<cell_test::CellHost> cell;
    // Script sources (non-empty = write to a temporary file and wire into the startup load order handler -> contract).
    std::string scriptHandlersSrc;
    std::string scriptContractSrc;

    bool start(std::uint32_t world_id) {
        config.worldId = world_id;
        config.host = "127.0.0.1";
        config.m1Port = 0;
        config.m1RouteJson = kRouteJson;
        config.tickRateMs = 20;
        if (!scriptHandlersSrc.empty() || !scriptContractSrc.empty()) {
            // TemporaryDirectory only computes the path, it does not create the directory — create it explicitly before writing (the silent
            // ofstream failure face: with the directory missing, f<< is a no-op and the reader only ever gets nullopt).
            std::error_code ec;
            std::filesystem::create_directories(files.path, ec);
        }
        if (!scriptHandlersSrc.empty()) {
            const auto path = files.path / "handlers.lua";
            std::ofstream f(path, std::ios::binary);
            f << scriptHandlersSrc;
            f.close();
            config.scriptHandersFile = path.string();
        }
        if (!scriptContractSrc.empty()) {
            const auto path = files.path / "contract.lua";
            std::ofstream f(path, std::ios::binary);
            f << scriptContractSrc;
            f.close();
            config.scriptContractFile = path.string();
        }
        try {
            world = std::make_unique<world_app::WorldApp>(config);
            world->start();
        } catch (const std::exception& e) {
            std::cout << "  world start failed: " << e.what() << std::endl;
            return false;
        }
        cell = std::make_unique<cell_test::CellHost>();
        cell->config = config;
        if (!cell->start(world->m1Link().listenPort(), 21, 0, &world->m1Link())) {
            std::cout << "  cell host start failed" << std::endl;
            return false;
        }
        cell->set_world_link(&world->m1Link());
        cell->pump_until_registered();
        if (!cell->registered()) {
            std::cout << "  cell not registered with world" << std::endl;
            return false;
        }
        return world->m1Link().listenPort() != 0;
    }

    void stop() {
        if (cell) {
            cell->stop();
            cell.reset();
        }
        if (world) {
            world->stop();
            world.reset();
        }
    }

    std::uint64_t resolveIntentPlayer(std::uint64_t session_id) const {
        return cell ? cell->resolveIntentPlayer(session_id) : 0;
    }
};

// Wait for the player entity to come online (the spawn intent is consumed at tick boundaries; a non-zero resolveIntentPlayer means
// the session has a bound player and the scene Avatar has entered AOI).
bool wait_player_spawned(cell_test::CellHost& cell, std::uint64_t session_id,
                         std::uint64_t player_id, int timeout_ms) {
    return wait_until(
        [&cell, session_id, player_id] {
            return cell.resolveIntentPlayer(session_id) == player_id;
        },
        timeout_ms);
}

// Gateway config: a real world M1 endpoint plus an optional WS ingress; base/login/directory faces all closed
// (admission defaults to allow, an absent activation face = legacy semantics, so the downlink path stays undisturbed).
gateway::GatewayConfig gateway_config(std::uint16_t world_m1_port,
                                      std::uint16_t ws_port) {
    gateway::GatewayConfig config;
    config.host = "127.0.0.1";
    config.port = probe_free_port();
    config.wsPort = ws_port;
    config.sessionTimeoutMs = 600000;         // keep heartbeat timeouts out of the way
    config.heartbeatCheckIntervalMs = 50;
    config.controlM1Port = 0;
    config.worldM1Host = "127.0.0.1";
    config.worldM1Port = world_m1_port;
    config.worldM1RouteJson = kRouteJson;
    config.baseM1Port = 0;                    // activation face closed: admission accepted means the player is bound
    return config;
}

// Establish a TCP session: connect to the gateway -> PING -> read the echoed session id from the PONG header -> admission binds the player.
bool tcp_establish(TcpTestClient& client, gateway::GatewayServer& server,
                   std::uint16_t port, std::uint64_t player_id,
                   std::uint64_t& session_id) {
    if (!client.connect("127.0.0.1", port)) {
        return false;
    }
    client.sendAll(frame_bytes(1, 0, ping_packet(0)));
    std::vector<std::uint8_t> reply;
    if (!client.recvLinkFrame(reply)) {
        return false;
    }
    session_id = header_of(reply).sessionId;
    if (session_id == 0) {
        return false;
    }
    return server.authenticateSession(session_id, player_id, "ticket");
}

// Establish a WS session: upgrade /game -> PING (a link frame wrapping a protocol frame) -> PONG -> admission binds the player.
bool ws_establish(WsTestClient& ws, gateway::GatewayServer& server,
                  std::uint16_t port, std::uint64_t player_id,
                  std::uint64_t& session_id) {
    if (!ws.connect("127.0.0.1", port)) {
        return false;
    }
    ws.sendAll(upgrade_request("/game"));
    std::string response;
    if (!ws.recvHttpResponse(response) ||
        response.find("101") == std::string::npos) {
        return false;
    }
    const auto link_frame = frame_bytes(1, 0, ping_packet(0));
    std::vector<std::uint8_t> ws_frame;
    append_masked_frame(ws_frame, ws::OpCode::kBinary, true,
                        link_frame.data(), link_frame.size(), 0x33);
    ws.sendAll(ws_frame);
    std::uint8_t opcode = 0;
    std::vector<std::uint8_t> payload;
    if (!ws.recvWsFrame(opcode, payload) ||
        opcode != static_cast<std::uint8_t>(ws::OpCode::kBinary)) {
        return false;
    }
    netlink::FrameParser parser;
    const auto outcome = parser.feed(payload);
    if (outcome.fatal || outcome.frames.empty()) {
        return false;
    }
    session_id = header_of(outcome.frames[0].payload).sessionId;
    if (session_id == 0) {
        return false;
    }
    return server.authenticateSession(session_id, player_id, "ticket");
}

// Single-player party-create chain: spawn the player entity (entity id = player id) -> party create request (frame header session id = this session).
void send_spawn_and_party(TcpTestClient& client, std::uint64_t player_id,
                          std::uint64_t session_id) {
    client.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn(player_id), session_id)));
    client.sendAll(frame_bytes(3, 0,
        protocol::MessageCodec::encode(protocol::PartyCreateRequest{}, session_id)));
}

// ---- 1. TCP client receives a World-initiated push ----

bool test_tcp_push_downlink() {
    std::cout << "Running: test_tcp_push_downlink..." << std::endl;
    WorldEnd world;
    TEST_ASSERT(world.start(44), "world started with M1 port");
    gateway::GatewayServer server(gateway_config(world.world->m1Link().listenPort(), 0));
    server.start();

    TcpTestClient client;
    std::uint64_t sid = 0;
    TEST_ASSERT(tcp_establish(client, server, server.listenPort(), 9001, sid),
                "tcp session established + authenticated");
    send_spawn_and_party(client, 9001, sid);

    ProtocolFrame out;
    std::vector<ProtocolFrame> sink;
    TEST_ASSERT(wait_tcp_frame(client, static_cast<std::uint16_t>(protocol::MessageType::PARTY_RESULT),
                               sid, out, sink, 8000),
                "world party result pushed to tcp client");
    const auto result = protocol::MessageCodec::decodeBody<protocol::PartyResult>(out.body);
    TEST_ASSERT(result.op == static_cast<std::int32_t>(protocol::SquadOp::PARTY_CREATE) &&
                    result.code == 0 && result.partyId != 0,
                "party create accepted, party id allocated");

    server.stop();
    world.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 2. WS client receives the same World push ----

bool test_ws_push_downlink() {
    std::cout << "Running: test_ws_push_downlink..." << std::endl;
    const auto ws_port = probe_free_port();
    TEST_ASSERT(ws_port != 0, "free ws port probed");
    WorldEnd world;
    TEST_ASSERT(world.start(45), "world started with M1 port");
    gateway::GatewayServer server(gateway_config(world.world->m1Link().listenPort(), ws_port));
    server.start();
    TEST_ASSERT(server.wsListenPort() != 0, "ws ingress listening");

    WsTestClient ws;
    std::uint64_t sid = 0;
    TEST_ASSERT(ws_establish(ws, server, server.wsListenPort(), 9002, sid),
                "ws session established + authenticated");

    const auto spawn = frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn(9002), sid));
    std::vector<std::uint8_t> ws_frame;
    append_masked_frame(ws_frame, ws::OpCode::kBinary, true,
                        spawn.data(), spawn.size(), 0x44);
    ws.sendAll(ws_frame);
    const auto party = frame_bytes(3, 0,
        protocol::MessageCodec::encode(protocol::PartyCreateRequest{}, sid));
    ws_frame.clear();
    append_masked_frame(ws_frame, ws::OpCode::kBinary, true,
                        party.data(), party.size(), 0x55);
    ws.sendAll(ws_frame);

    ProtocolFrame out;
    std::vector<ProtocolFrame> sink;
    TEST_ASSERT(wait_ws_frame(ws, static_cast<std::uint16_t>(protocol::MessageType::PARTY_RESULT),
                              sid, out, sink, 8000),
                "world party result pushed to ws client");
    const auto result = protocol::MessageCodec::decodeBody<protocol::PartyResult>(out.body);
    TEST_ASSERT(result.op == static_cast<std::int32_t>(protocol::SquadOp::PARTY_CREATE) &&
                    result.code == 0 && result.partyId != 0,
                "party create accepted over ws");

    server.stop();
    world.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 3. Pushes are session-addressed: non-leader sessions never see PARTY_RESULT ----

bool test_push_session_addressed() {
    std::cout << "Running: test_push_session_addressed..." << std::endl;
    WorldEnd world;
    TEST_ASSERT(world.start(46), "world started with M1 port");
    gateway::GatewayServer server(gateway_config(world.world->m1Link().listenPort(), 0));
    server.start();

    // A = leader session: spawn entity + create party.
    TcpTestClient leader;
    std::uint64_t sid_a = 0;
    TEST_ASSERT(tcp_establish(leader, server, server.listenPort(), 9011, sid_a),
                "leader session established + authenticated");
    send_spawn_and_party(leader, 9011, sid_a);

    // B = observer session: spawn entity only, no party.
    TcpTestClient observer;
    std::uint64_t sid_b = 0;
    TEST_ASSERT(tcp_establish(observer, server, server.listenPort(), 9012, sid_b),
                "observer session established + authenticated");
    observer.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn(9012), sid_b)));

    ProtocolFrame out_a;
    std::vector<ProtocolFrame> sink_a;
    TEST_ASSERT(wait_tcp_frame(leader, static_cast<std::uint16_t>(protocol::MessageType::PARTY_RESULT),
                               sid_a, out_a, sink_a, 8000),
                "leader receives its own party result");
    const auto result = protocol::MessageCodec::decodeBody<protocol::PartyResult>(out_a.body);
    TEST_ASSERT(result.op == static_cast<std::int32_t>(protocol::SquadOp::PARTY_CREATE) &&
                    result.code == 0,
                "leader party create accepted");

    // B must not see PARTY_RESULT within the window (isolation proven on the wire-visible face).
    ProtocolFrame out_b;
    std::vector<ProtocolFrame> sink_b;
    TEST_ASSERT(!wait_tcp_frame(observer,
                                static_cast<std::uint16_t>(protocol::MessageType::PARTY_RESULT),
                                sid_b, out_b, sink_b, 1500),
                "observer receives no party result");
    for (const auto& f : sink_b) {
        TEST_ASSERT(f.type != static_cast<std::uint16_t>(protocol::MessageType::PARTY_RESULT),
                    "no party result of any session reached observer");
    }

    server.stop();
    world.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 3.5 Downlink binds the live session only: stale downlinks do not cross wires, and after resume they follow the new connection ----
//
// Three faces of the real chain (World 939 -> gateway sendToClient session gate; no drop-notification wiring on the World side means
// A's entity stays in the scene and A's addressed copies keep being produced):
//   ① Within the retention window: A drops and is retained (connectionId=0) -> AOI broadcasts still address sid_a ->
//     the gateway gate delivers to no socket (B's wire face sees zero sid_a frames) + the counter advances;
//   ② Resume within the window: A reconnects with the same id -> broadcast headers bearing sid_a are really delivered to the new socket (the binding follows
//     the live session and does not die with the old connection);
//   ③ Window expiry destroys the session: the session is removed -> a late 939(sid_a) lands in the unknown-session gate ->
//     not delivered + the gateway survives (B PING -> PONG).

bool test_downlink_binds_live_session_only() {
    std::cout << "Running: test_downlink_binds_live_session_only..." << std::endl;
    WorldEnd world;
    TEST_ASSERT(world.start(60), "world started with M1 port");
    auto config = gateway_config(world.world->m1Link().listenPort(), 0);
    config.sessionRetentionMs = 800;  // shortened drop retention window: covers both the resume-within-window and destroy-after-window faces
    gateway::GatewayServer server(config);
    server.start();

    // A at the origin, B in view at (1,0,0) — when B moves, the broadcast reaches A's addressed copy.
    TcpTestClient a;
    std::uint64_t sid_a = 0;
    TEST_ASSERT(tcp_establish(a, server, server.listenPort(), 9501, sid_a),
                "session A established + authenticated");
    a.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn_at(9501, 0.0f, 0.0f, 0.0f), sid_a)));
    TEST_ASSERT(wait_player_spawned(*world.cell, sid_a, 9501, 8000), "A spawned");

    TcpTestClient b;
    std::uint64_t sid_b = 0;
    TEST_ASSERT(tcp_establish(b, server, server.listenPort(), 9502, sid_b),
                "session B established + authenticated");
    b.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn_at(9502, 1.0f, 0.0f, 0.0f), sid_b)));
    TEST_ASSERT(wait_player_spawned(*world.cell, sid_b, 9502, 8000), "B spawned");

    const auto drops0 = server.staleDownlinkDrops();

    // ① A drops and is retained: connection torn down, session kept (connectionId=0) -> the broadcast carries a sid_a copy
    //    -> it lands in the gate undelivered, and B sees only its own re-addressed header.
    a.close();
    TEST_ASSERT(wait_until([&] { return server.getRegisteredConnectionCount() == 1; }, 2000),
                "A connection torn down, session retained");
    b.sendAll(frame_bytes(3, 0,
        protocol::MessageCodec::encode(make_move(9502, 2.0f, 0.0f, 0.0f), sid_b)));
    ProtocolFrame out_b;
    std::vector<ProtocolFrame> sink_b;
    TEST_ASSERT(wait_tcp_frame(b, static_cast<std::uint16_t>(protocol::MessageType::CELL_ENTITY_MOVE),
                               sid_b, out_b, sink_b, 8000),
                "B receives its own re-addressed move while A retained");
    TEST_ASSERT(wait_until([&] { return server.staleDownlinkDrops() > drops0; }, 2000),
                "stale downlink for retained session counted (connectionId=0 gate)");
    for (const auto& f : sink_b) {
        TEST_ASSERT(f.session_id != sid_a,
                    "no frame bearing stale sid_a reached B while A retained");
    }

    // ② Resume within the window: A reconnects with the same id -> downlink follows the live session's new connection (wire-visible).
    TcpTestClient a2;
    TEST_ASSERT(a2.connect("127.0.0.1", server.listenPort()), "A reconnected");
    a2.sendAll(frame_bytes(1, 0, ping_packet(sid_a)));
    std::vector<std::uint8_t> reply;
    TEST_ASSERT(a2.recvLinkFrame(reply), "resume pong received");
    TEST_ASSERT(header_of(reply).sessionId == sid_a, "same session id resumed");
    TEST_ASSERT(wait_until([&] { return server.getRegisteredConnectionCount() == 2; }, 2000),
                "A connection re-registered");
    b.sendAll(frame_bytes(4, 0,
        protocol::MessageCodec::encode(make_move(9502, 3.0f, 0.0f, 0.0f), sid_b)));
    ProtocolFrame out_a;
    std::vector<ProtocolFrame> sink_a;
    TEST_ASSERT(wait_tcp_frame(a2, static_cast<std::uint16_t>(protocol::MessageType::CELL_ENTITY_MOVE),
                               sid_a, out_a, sink_a, 8000),
                "resumed A receives re-addressed move on NEW connection");
    const auto move = protocol::MessageCodec::decodeBody<protocol::CellEntityMove>(out_a.body);
    TEST_ASSERT(move.entityId == 9502, "move body is B's broadcast");

    // ③ Window expiry destroys the session: the session is removed -> a late 939(sid_a) lands in the unknown-session gate.
    a2.close();
    TEST_ASSERT(wait_until([&] { return server.getSessionCount() == 1; }, 4000),
                "A session destroyed after retention window");
    const auto drops1 = server.staleDownlinkDrops();
    b.sendAll(frame_bytes(5, 0,
        protocol::MessageCodec::encode(make_move(9502, 4.0f, 0.0f, 0.0f), sid_b)));
    ProtocolFrame out_b2;
    std::vector<ProtocolFrame> sink_b2;
    TEST_ASSERT(wait_tcp_frame(b, static_cast<std::uint16_t>(protocol::MessageType::CELL_ENTITY_MOVE),
                               sid_b, out_b2, sink_b2, 8000),
                "B still served after A destroyed");
    TEST_ASSERT(wait_until([&] { return server.staleDownlinkDrops() > drops1; }, 2000),
                "late downlink for destroyed session counted (unknown session gate)");
    for (const auto& f : sink_b2) {
        TEST_ASSERT(f.session_id != sid_a,
                    "no frame bearing destroyed sid_a reached B");
    }
    b.sendAll(frame_bytes(6, 0, ping_packet(sid_b)));
    TEST_ASSERT(b.recvLinkFrame(reply), "gateway healthy after stale drops (pong)");

    server.stop();
    world.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 4. AOI move broadcasts reach only in-view sessions (wire-visible: real clients receive frames) ----

bool test_aoi_broadcast_to_viewers() {
    std::cout << "Running: test_aoi_broadcast_to_viewers..." << std::endl;
    WorldEnd world;
    TEST_ASSERT(world.start(47), "world started with M1 port");
    gateway::GatewayServer server(gateway_config(world.world->m1Link().listenPort(), 0));
    server.start();

    // mover at the origin; near in view at (1,0,0); far out of view at (500,0,0) (the world default
    // view radius is 200; the SceneAoi class default of 20 does not apply).
    TcpTestClient mover;
    std::uint64_t sid_mover = 0;
    TEST_ASSERT(tcp_establish(mover, server, server.listenPort(), 9201, sid_mover),
                "mover session established");
    mover.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn_at(9201, 0.0f, 0.0f, 0.0f), sid_mover)));

    TcpTestClient near_c;
    std::uint64_t sid_near = 0;
    TEST_ASSERT(tcp_establish(near_c, server, server.listenPort(), 9202, sid_near),
                "near viewer session established");
    near_c.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn_at(9202, 1.0f, 0.0f, 0.0f), sid_near)));

    TcpTestClient far_c;
    std::uint64_t sid_far = 0;
    TEST_ASSERT(tcp_establish(far_c, server, server.listenPort(), 9203, sid_far),
                "far client session established");
    far_c.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn_at(9203, 500.0f, 0.0f, 0.0f), sid_far)));

    // Move only after all three players have spawned — AOI visibility relations are established by scene.enter.
    TEST_ASSERT(wait_player_spawned(*world.cell, sid_mover, 9201, 8000), "mover spawned");
    TEST_ASSERT(wait_player_spawned(*world.cell, sid_near, 9202, 8000), "near viewer spawned");
    TEST_ASSERT(wait_player_spawned(*world.cell, sid_far, 9203, 8000), "far client spawned");

    // Drain lead-in frames (spawn produces no reply, but this isolates the far negative-case assertion).
    {
        std::vector<std::uint8_t> scratch;
        while (mover.recvLinkFrame(scratch)) {}
        while (near_c.recvLinkFrame(scratch)) {}
        while (far_c.recvLinkFrame(scratch)) {}
    }

    // mover moves: world broadcasts to every player in view (including itself).
    mover.sendAll(frame_bytes(3, 0,
        protocol::MessageCodec::encode(make_move(9201, 3.0f, 0.0f, 0.0f), sid_mover)));

    ProtocolFrame out_near;
    std::vector<ProtocolFrame> sink_near;
    TEST_ASSERT(wait_tcp_frame(near_c, static_cast<std::uint16_t>(protocol::MessageType::CELL_ENTITY_MOVE),
                               sid_near, out_near, sink_near, 8000),
                "near viewer receives re-addressed move broadcast");
    const auto move = protocol::MessageCodec::decodeBody<protocol::CellEntityMove>(out_near.body);
    TEST_ASSERT(move.entityId == 9201 && move.newPos.x == 3.0f && move.newPos.y == 0.0f,
                "move body intact for near viewer (entity + new position)");

    // Self echo (server-authoritative: the mover learns that it moved).
    ProtocolFrame out_self;
    std::vector<ProtocolFrame> sink_self;
    TEST_ASSERT(wait_tcp_frame(mover, static_cast<std::uint16_t>(protocol::MessageType::CELL_ENTITY_MOVE),
                               sid_mover, out_self, sink_self, 8000),
                "mover receives its own move echo");

    // The out-of-view client must not receive any move broadcast.
    ProtocolFrame out_far;
    std::vector<ProtocolFrame> sink_far;
    TEST_ASSERT(!wait_tcp_frame(far_c, static_cast<std::uint16_t>(protocol::MessageType::CELL_ENTITY_MOVE),
                                sid_far, out_far, sink_far, 1500),
                "far client receives no move broadcast");
    for (const auto& f : sink_far) {
        TEST_ASSERT(f.type != static_cast<std::uint16_t>(protocol::MessageType::CELL_ENTITY_MOVE),
                    "no move frame of any session reached far client");
    }

    server.stop();
    world.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 5. An in-view WS client receives the same move broadcast (cross-transport) ----

bool test_aoi_broadcast_to_ws_viewer() {
    std::cout << "Running: test_aoi_broadcast_to_ws_viewer..." << std::endl;
    const auto ws_port = probe_free_port();
    TEST_ASSERT(ws_port != 0, "free ws port probed");
    WorldEnd world;
    TEST_ASSERT(world.start(48), "world started with M1 port");
    gateway::GatewayServer server(gateway_config(world.world->m1Link().listenPort(), ws_port));
    server.start();
    TEST_ASSERT(server.wsListenPort() != 0, "ws ingress listening");

    TcpTestClient mover;
    std::uint64_t sid_mover = 0;
    TEST_ASSERT(tcp_establish(mover, server, server.listenPort(), 9211, sid_mover),
                "tcp mover session established");
    mover.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn_at(9211, 0.0f, 0.0f, 0.0f), sid_mover)));

    WsTestClient viewer;
    std::uint64_t sid_viewer = 0;
    TEST_ASSERT(ws_establish(viewer, server, server.wsListenPort(), 9212, sid_viewer),
                "ws viewer session established");
    // WS uplink: a link frame wrapping a protocol frame, client-masked.
    const auto spawn = frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn_at(9212, 2.0f, 0.0f, 0.0f), sid_viewer));
    std::vector<std::uint8_t> ws_spawn;
    append_masked_frame(ws_spawn, ws::OpCode::kBinary, true, spawn.data(), spawn.size(), 0x77);
    viewer.sendAll(ws_spawn);

    TEST_ASSERT(wait_player_spawned(*world.cell, sid_mover, 9211, 8000), "mover spawned");
    TEST_ASSERT(wait_player_spawned(*world.cell, sid_viewer, 9212, 8000), "ws viewer spawned");

    {
        std::vector<std::uint8_t> scratch;
        while (mover.recvLinkFrame(scratch)) {}
        for (int i = 0; i < 8; ++i) {
            std::uint8_t op = 0;
            std::vector<std::uint8_t> p;
            if (!viewer.recvWsFrame(op, p)) {
                break;
            }
        }
    }

    mover.sendAll(frame_bytes(3, 0,
        protocol::MessageCodec::encode(make_move(9211, 5.0f, 0.0f, 0.0f), sid_mover)));

    ProtocolFrame out;
    std::vector<ProtocolFrame> sink;
    TEST_ASSERT(wait_ws_frame(viewer, static_cast<std::uint16_t>(protocol::MessageType::CELL_ENTITY_MOVE),
                              sid_viewer, out, sink, 8000),
                "ws viewer receives re-addressed move broadcast");
    const auto move = protocol::MessageCodec::decodeBody<protocol::CellEntityMove>(out.body);
    TEST_ASSERT(move.entityId == 9211 && move.newPos.x == 5.0f,
                "move body intact for ws viewer");

    server.stop();
    world.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 6. Skill damage broadcast: zero-session-id headers re-addressed per viewer (combat delivery face) ----

bool test_skill_damage_broadcast() {
    std::cout << "Running: test_skill_damage_broadcast..." << std::endl;
    WorldEnd world;
    TEST_ASSERT(world.start(49), "world started with M1 port");
    gateway::GatewayServer server(gateway_config(world.world->m1Link().listenPort(), 0));
    server.start();

    // caster and target are both in view (radius 200); the CombatDamage frame header session id is 0,
    // so the downlink must be re-addressed with each viewer's session id to be routable.
    TcpTestClient caster;
    std::uint64_t sid_caster = 0;
    TEST_ASSERT(tcp_establish(caster, server, server.listenPort(), 9301, sid_caster),
                "caster session established");
    caster.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn_at(9301, 0.0f, 0.0f, 0.0f), sid_caster)));

    TcpTestClient target;
    std::uint64_t sid_target = 0;
    TEST_ASSERT(tcp_establish(target, server, server.listenPort(), 9302, sid_target),
                "target session established");
    target.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn_at(9302, 1.0f, 0.0f, 0.0f), sid_target)));

    TEST_ASSERT(wait_player_spawned(*world.cell, sid_caster, 9301, 8000), "caster spawned");
    TEST_ASSERT(wait_player_spawned(*world.cell, sid_target, 9302, 8000), "target spawned");
    {
        std::vector<std::uint8_t> scratch;
        while (caster.recvLinkFrame(scratch)) {}
        while (target.recvLinkFrame(scratch)) {}
    }

    // Cast: COMBAT_SKILL_CAST -> world broadcasts COMBAT_DAMAGE to everyone in the target's view.
    protocol::CombatSkillCast cast;
    cast.casterId = 9301;
    cast.targetId = 9302;
    cast.skillId = 7;
    cast.casterPos = {0.0f, 0.0f, 0.0f};
    cast.targetPos = {1.0f, 0.0f, 0.0f};
    caster.sendAll(frame_bytes(3, 0, protocol::MessageCodec::encode(cast, sid_caster)));

    // The target receives the damage frame (frame header session id = this session, body intact).
    ProtocolFrame out_target;
    std::vector<ProtocolFrame> sink_target;
    TEST_ASSERT(wait_tcp_frame(target, static_cast<std::uint16_t>(protocol::MessageType::COMBAT_DAMAGE),
                               sid_target, out_target, sink_target, 8000),
                "target receives re-addressed damage broadcast");
    const auto damage = protocol::MessageCodec::decodeBody<protocol::CombatDamage>(out_target.body);
    TEST_ASSERT(damage.targetId == 9302 && damage.sourceId == 9301 && damage.damage == -10,
                "damage body intact for target");

    // The caster is also within the target's view and receives the same broadcast (addressed with its own session id).
    ProtocolFrame out_caster;
    std::vector<ProtocolFrame> sink_caster;
    TEST_ASSERT(wait_tcp_frame(caster, static_cast<std::uint16_t>(protocol::MessageType::COMBAT_DAMAGE),
                               sid_caster, out_caster, sink_caster, 8000),
                "caster receives the same broadcast addressed to its own session");

    server.stop();
    world.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 7. Client message -> Lua contract route consumption -> world module attaching a push source (script-sourced frame loop) ----
// CELL_ENTITY_MOVE uplink -> C++ handler (authoritative state) -> dispatch_script_intent invokes Lua cell_entity_move with arguments via the
// contract route -> the script's world.broadcast_viewers attaches a push source ->
// headers re-addressed per viewer go out over the 939 downlink. The wire-visible face accepts "client message reaching Lua/scene logic".
bool test_lua_intent_push_loop() {
    WorldEnd world;
    // The contract covers only the move route: route 926 -> the global function cell_entity_move (the parameter face =
    // the frame body entity field plus old/new coordinates, pushed as typed LuaValues).
    world.scriptContractSrc =
        "return { routes = { [" +
        std::to_string(static_cast<int>(apollo::contract::gen::MsgId::cell_entity_move)) +
        "] = 'cell_entity_move' }, write_whitelist = {}, version = 1 }\n";
    world.scriptHandlersSrc =
        "cell_entity_move = function(entity_id, ox, oy, oz, nx, ny, nz)\n"
        "  world.broadcast_viewers(entity_id, 7777, 'lua-push:' .. tostring(nx))\n"
        "end\n";
    TEST_ASSERT(world.start(51), "world started with script + contract");
    gateway::GatewayServer server(gateway_config(world.world->m1Link().listenPort(), 0));
    server.start();

    // mover and viewer are adjacent (both within the radius-200 view): after the move both should receive the script-sourced
    // 7777 frame (viewer observing + mover self echo), with frame headers re-addressed per recipient.
    TcpTestClient mover;
    std::uint64_t sid_mover = 0;
    TEST_ASSERT(tcp_establish(mover, server, server.listenPort(), 9401, sid_mover),
                "mover session established");
    mover.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn_at(9401, 0.0f, 0.0f, 0.0f), sid_mover)));

    TcpTestClient viewer;
    std::uint64_t sid_viewer = 0;
    TEST_ASSERT(tcp_establish(viewer, server, server.listenPort(), 9402, sid_viewer),
                "viewer session established");
    viewer.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_player_spawn_at(9402, 1.0f, 0.0f, 0.0f), sid_viewer)));

    TEST_ASSERT(wait_player_spawned(*world.cell, sid_mover, 9401, 8000), "mover spawned");
    TEST_ASSERT(wait_player_spawned(*world.cell, sid_viewer, 9402, 8000), "viewer spawned");
    {
        std::vector<std::uint8_t> scratch;
        while (mover.recvLinkFrame(scratch)) {}
        while (viewer.recvLinkFrame(scratch)) {}
    }

    // Move uplink: the C++ handler records the authoritative state first, then the Lua route consumes it with arguments and attaches a push source.
    mover.sendAll(frame_bytes(3, 0,
        protocol::MessageCodec::encode(make_move(9401, 3.0f, 0.0f, 0.0f), sid_mover)));

    // The viewer receives the script-sourced frame: type 7777, addressed with its own session id, body = lua-push: .. tostring(nx).
    // In Lua 5.4 tostring(3.0) yields 3.0, hence the prefix match.
    ProtocolFrame out_viewer;
    std::vector<ProtocolFrame> sink_viewer;
    TEST_ASSERT(wait_tcp_frame(viewer, 7777, sid_viewer, out_viewer, sink_viewer, 8000),
                "viewer receives lua-sourced broadcast");
    const std::string body_viewer(out_viewer.body.begin(), out_viewer.body.end());
    TEST_ASSERT(body_viewer.rfind("lua-push:3", 0) == 0,
                "lua body carries new-x argument (tostring(3.0) prefix)");

    // mover self echo: the same broadcast arrives at itself, addressed with its own session id.
    ProtocolFrame out_mover;
    std::vector<ProtocolFrame> sink_mover;
    TEST_ASSERT(wait_tcp_frame(mover, 7777, sid_mover, out_mover, sink_mover, 8000),
                "mover receives its own lua-sourced broadcast");

    server.stop();
    world.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- 8. Duplicate/out-of-order rules: replayed frames gated out, gaps tolerated, zero sequence passthrough (wire-visible negative cases) ----
// The gate sits in the gateway session layer and tracks a watermark by protocol header sequence: <= watermark = replay/duplicate is not dispatched,
// > watermark (gaps included) = accepted, 0 = unordered placeholder passthrough that does not advance the watermark. The mover self echo of the
// AOI move broadcast serves as the "accepted" evidence face — an unaccepted duplicate means zero frames arrive.
bool test_uplink_duplicate_frames_gated() {
    std::cout << "Running: test_uplink_duplicate_frames_gated..." << std::endl;

    WorldEnd world;
    TEST_ASSERT(world.start(52), "world started with M1 port");
    gateway::GatewayServer server(gateway_config(world.world->m1Link().listenPort(), 0));
    server.start();

    TcpTestClient mover;
    std::uint64_t sid = 0;
    TEST_ASSERT(tcp_establish(mover, server, server.listenPort(), 9501, sid),
                "mover session established");

    // nextSequence is a process-global increment (PING already consumed a number) — take a fresh base after the session is established so the test
    // sequence is always greater than the watermark left by the PING; the verdict never depends on the counter's absolute value.
    const auto base = protocol::MessageCodec::nextSequence();

    const auto spawn = with_sequence(
        protocol::MessageCodec::encode(make_player_spawn_at(9501, 0.0f, 0.0f, 0.0f), sid),
        base + 1);
    mover.sendAll(frame_bytes(2, 0, spawn));
    TEST_ASSERT(wait_player_spawned(*world.cell, sid, 9501, 8000),
                "spawn accepted and bound (seq advances watermark)");

    const auto move_a = with_sequence(
        protocol::MessageCodec::encode(make_move(9501, 3.0f, 0.0f, 0.0f), sid), base + 2);
    mover.sendAll(frame_bytes(3, 0, move_a));
    ProtocolFrame out;
    std::vector<ProtocolFrame> sink;
    const auto move_type = static_cast<std::uint16_t>(protocol::MessageType::CELL_ENTITY_MOVE);
    TEST_ASSERT(wait_tcp_frame(mover, move_type, sid, out, sink, 8000),
                "move A broadcast to mover");

    // Original-frame replay (same sequence base+2 <= watermark): gated out — zero move frames in the window.
    mover.sendAll(frame_bytes(3, 0, move_a));
    TEST_ASSERT(!wait_tcp_frame(mover, move_type, sid, out, sink, 500),
                "replayed frame gated out");

    // Forward gap (base+2 -> base+7): holes from stream frame loss are tolerated; accepted and broadcast.
    const auto move_b = with_sequence(
        protocol::MessageCodec::encode(make_move(9501, 4.0f, 0.0f, 0.0f), sid), base + 7);
    mover.sendAll(frame_bytes(3, 0, move_b));
    TEST_ASSERT(wait_tcp_frame(mover, move_type, sid, out, sink, 8000),
                "forward gap tolerated");

    // Stale replay (base+2 < watermark base+7): intercepted by the same gate.
    mover.sendAll(frame_bytes(3, 0, move_a));
    TEST_ASSERT(!wait_tcp_frame(mover, move_type, sid, out, sink, 500),
                "stale replay gated out");

    // Zero-sequence placeholders (unordered semantics): both frames pass through and are accepted — zero sequence does not advance the watermark and skips dedup.
    for (const auto step : {5.0f, 6.0f}) {
        mover.sendAll(frame_bytes(3, 0,
            with_sequence(protocol::MessageCodec::encode(make_move(9501, step, 0.0f, 0.0f), sid), 0)));
        TEST_ASSERT(wait_tcp_frame(mover, move_type, sid, out, sink, 8000),
                    "zero-sequence frame passes through");
    }

    server.stop();
    world.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// audit m2 (P1#11 ingress regression protection): a corrupt client frame (a legal PING header — dispatch classifies it as
// Heartbeat; a truncated body — decodeBody throws bare) hits the backstop wing of handleClientMessage and converts to
// disconnect semantics: the session is removed and the process carries on. Re-verified with the try/catch removed: an exception escaping the host pump
// thread triggers std::terminate and kills the process, so the case never reaches its assertions.
bool test_corrupt_body_frame_disconnects_session() {
    std::cout << "Running: test_corrupt_body_frame_disconnects_session..." << std::endl;

    gateway::GatewayServer server(gateway_config(0, 0));
    server.start();

    TcpTestClient client;
    std::uint64_t sid = 0;
    TEST_ASSERT(tcp_establish(client, server, server.listenPort(), 9601, sid),
                "session established");
    TEST_ASSERT(server.getSessionCount() == 1, "session created");

    // Corrupt frame: legal header (type=PING), body truncated to 2 bytes (decodeBody<Ping> throws)
    auto corrupt = ping_packet(sid);
    TEST_ASSERT(corrupt.size() > sizeof(protocol::MessageHeader) + 2,
                "ping frame has a body to truncate");
    corrupt.resize(sizeof(protocol::MessageHeader) + 2);
    client.sendAll(frame_bytes(2, 0, corrupt));

    // Backstop wing: session removed (disconnect semantics), process unharmed — poll until the pump thread winds down
    bool removed = false;
    for (int i = 0; i < 250; ++i) {
        if (server.getSessionCount() == 0) {
            removed = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    TEST_ASSERT(removed, "corrupt frame disconnects session");
    TEST_ASSERT(server.isRunning(), "gateway survives corrupt frame");

    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// L122 forward-reply frame receive: Base forward replies come back to this session over the baseResponse downlink face —
// read frames until the credit reply for this session matches (heterogeneous frames seen along the way are dropped).
bool wait_credit_reply(TcpTestClient& client, std::uint64_t want_request,
                       std::uint64_t want_session, const char* what) {
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds(8000);
    for (;;) {
        std::vector<std::uint8_t> payload;
        if (client.recvLinkFrame(payload)) {
            player_store::business::ScoreCreditReply reply;
            protocol::SessionID reply_session = 0;
            if (player_store::business::decodeFrame(payload, reply, reply_session) &&
                reply.request_id == want_request) {
                TEST_ASSERT(reply.accepted, what);
                TEST_ASSERT(reply_session == want_session, "reply session addressed");
                return true;
            }
        }
        TEST_ASSERT(std::chrono::steady_clock::now() < deadline, what);
        std::this_thread::sleep_for(kTick);
    }
}

// L122 base-business direct routing: when the route snapshot declares a home Base endpoint (918 base_host/base_port
// <- 915 assignment <- the directory roster), the Base forward connects directly to the snapshot endpoint; an undeclared snapshot = fall back to the activation
// face static link (legacy semantics, zero regression). The static link (A) and the directory home (B) sit on two separate Bases — the credit
// landing on B proves the snapshot direct face was used rather than the static link.
bool test_base_forward_via_directory_endpoint() {
    std::cout << "Running: test_base_forward_via_directory_endpoint..." << std::endl;

    TemporaryDirectory files;
    player_store::PlayerStoreConfig baseAConfig;
    baseAConfig.host = "127.0.0.1";
    baseAConfig.m1Enabled = true;
    baseAConfig.m1Port = 0;
    baseAConfig.m1SelfName = "base-a";
    baseAConfig.m1EndpointName = "gateway";
    baseAConfig.m1RouteJson = kRouteJson;
    baseAConfig.dataDir = (files.path / "a/players").string();
    baseAConfig.journalPath = (files.path / "a/journal/persist.log").string();
    StoreHost baseA(baseAConfig, 0, 0, 0, 0);
    TEST_ASSERT(baseA.store->m1_listen_port() != 0, "base A M1 face listening");
    TEST_ASSERT(baseA.store->adoptPlayer(1301, "", 0, 0, 2), "seed base A 1301");
    TEST_ASSERT(baseA.store->adoptPlayer(1302, "", 0, 0, 2), "seed base A 1302");

    player_store::PlayerStoreConfig baseBConfig;
    baseBConfig.host = "127.0.0.1";
    baseBConfig.m1Enabled = true;
    baseBConfig.m1Port = 0;
    baseBConfig.m1SelfName = "base-b";
    baseBConfig.m1EndpointName = "gateway";
    baseBConfig.m1RouteJson = kRouteJson;
    baseBConfig.dataDir = (files.path / "b/players").string();
    baseBConfig.journalPath = (files.path / "b/journal/persist.log").string();
    StoreHost baseB(baseBConfig, 0, 0, 0, 0);
    TEST_ASSERT(baseB.store->m1_listen_port() != 0, "base B M1 face listening");
    TEST_ASSERT(baseB.store->adoptPlayer(1301, "", 0, 0, 2), "seed base B 1301");

    // A real OnlineDirectory plus an M1 control face (ephemeral) — the gateway route-resolution face dials here.
    online_directory::OnlineDirectory directory(0);
    directory.set_m1_face(0, kRouteJson);
    directory.start();
    TEST_ASSERT(directory.listenPort() != 0, "directory M1 face listening");

    // The activation-face static link points at A; the directory route-resolution face points at the directory — the two endpoints being separate is a precondition of this case.
    gateway::GatewayConfig config;
    config.host = "127.0.0.1";
    config.port = probe_free_port();
    config.sessionTimeoutMs = 600000;
    config.heartbeatCheckIntervalMs = 50;
    config.controlM1Port = 0;
    config.worldM1Host = "127.0.0.1";
    config.worldM1Port = 0;
    config.worldM1RouteJson = kRouteJson;
    config.baseM1Host = "127.0.0.1";
    config.baseM1Port = baseA.store->m1_listen_port();
    config.directoryM1Host = "127.0.0.1";
    config.directoryM1Port = directory.listenPort();
    config.gatewayId = 88;
    gateway::GatewayServer server(config);
    server.start();
    TEST_ASSERT(wait_until([&] { return server.baseActivationReady(); }, 3000),
                "static base A activation link up");
    TEST_ASSERT(wait_until([&] { return server.routeResolutionReady(); }, 3000),
                "directory route resolution link up");

    TcpTestClient declaredClient;
    std::uint64_t declaredSession = 0;
    TEST_ASSERT(tcp_establish(declaredClient, server, server.listenPort(), 1301,
                              declaredSession),
                "declared player session established");
    TcpTestClient undeclaredClient;
    std::uint64_t undeclaredSession = 0;
    TEST_ASSERT(tcp_establish(undeclaredClient, server, server.listenPort(), 1302,
                              undeclaredSession),
                "undeclared player session established");

    // Directory roster (915 assignments come into effect as actually dialed at login): 1301 declares its home Base = B; 1302 is
    // on the roster but carries no endpoint (Base face closed / not-accepted contract) = undeclared. Snapshot lazy resolution is triggered by the first
    // World intent after this — the roster lands in the directory before the intent.
    const auto seed_directory = [&](std::uint64_t player_id, std::uint64_t session_id,
                                    std::uint16_t base_port) {
        apollo::game::base::SessionBinding binding;
        binding.session_id = session_id;
        binding.gateway_id = 88;
        binding.gateway_addr = "127.0.0.1:" + std::to_string(server.listenPort());
        binding.session_version = 1;
        TEST_ASSERT(directory.bindSession(player_id, binding), "directory bind");
        apollo::game::base::WorldAssignment assignment;
        assignment.world_id = 2;
        assignment.space_id = player_id == 1301 ? 501 : 502;
        assignment.route_version = 1;
        if (base_port != 0) {
            assignment.base_host = "127.0.0.1";
            assignment.base_port = base_port;
        }
        TEST_ASSERT(directory.assignWorld(player_id, assignment), "directory assign");
        return true;
    };
    seed_directory(1301, declaredSession, baseB.store->m1_listen_port());
    seed_directory(1302, undeclaredSession, 0);

    // The first World intent triggers lazy resolution (ensureRouteSnapshot) — the snapshot materializes from the directory assignment.
    declaredClient.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_move(1301, 1, 2, 3), declaredSession)));
    undeclaredClient.sendAll(frame_bytes(2, 0,
        protocol::MessageCodec::encode(make_move(1302, 4, 5, 6), undeclaredSession)));

    const auto initialResolves = server.baseForwardResolves();
    const auto initialRejections = server.baseForwardRejections();
    player_store::business::ScoreCreditRequest declaredRequest;
    declaredRequest.request_id = 91;
    declaredRequest.player_id = 1301;
    declaredRequest.score = 30;
    declaredRequest.source_zone_id = 7;
    declaredClient.sendAll(frame_bytes(3, 0,
        player_store::business::encodeFrame(declaredRequest, declaredSession)));
    player_store::business::ScoreCreditRequest undeclaredRequest;
    undeclaredRequest.request_id = 92;
    undeclaredRequest.player_id = 1302;
    undeclaredRequest.score = 40;
    undeclaredRequest.source_zone_id = 7;
    undeclaredClient.sendAll(frame_bytes(3, 0,
        player_store::business::encodeFrame(undeclaredRequest, undeclaredSession)));

    // Both forwards reply to their own sessions (snapshot direct and static fallback share the baseResponse downlink face).
    wait_credit_reply(declaredClient, 91, declaredSession,
                      "declared base forwarded reply reached the session");
    wait_credit_reply(undeclaredClient, 92, undeclaredSession,
                      "static base fallback reply reached the session");

    // Landing split: 1301 (snapshot-declared endpoint) lands on B and not on A; 1302 (snapshot-undeclared) lands on the
    // static link A with no trace on B.
    const auto declaredAvatarB = baseB.store->findAvatar(1301);
    TEST_ASSERT(declaredAvatarB &&
                declaredAvatarB->progress(apollo::game::base::AvatarRewardSink::kExpKey) == 30,
                "declared endpoint forward landed on the directory base B");
    TEST_ASSERT(baseA.store->findAvatar(1301) == nullptr ||
                baseA.store->findAvatar(1301)->progress(
                    apollo::game::base::AvatarRewardSink::kExpKey) == 0,
                "declared forward did not land on the static base A");
    const auto fallbackAvatarA = baseA.store->findAvatar(1302);
    TEST_ASSERT(fallbackAvatarA &&
                fallbackAvatarA->progress(apollo::game::base::AvatarRewardSink::kExpKey) == 40,
                "undeclared forward fell back to the static base A");
    TEST_ASSERT(baseB.store->findAvatar(1302) == nullptr,
                "undeclared forward left no trace on base B");
    TEST_ASSERT(server.baseForwardResolves() == initialResolves + 1,
                "declared forward attempted endpoint resolution");
    TEST_ASSERT(server.baseForwardRejections() == initialRejections,
                "no forward rejected (declared direct + undeclared static fallback)");

    server.stop();
    directory.stop();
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
        {"tcp_push_downlink", test_tcp_push_downlink},
        {"ws_push_downlink", test_ws_push_downlink},
        {"push_session_addressed", test_push_session_addressed},
        {"downlink_binds_live_session_only", test_downlink_binds_live_session_only},
        {"aoi_broadcast_to_viewers", test_aoi_broadcast_to_viewers},
        {"aoi_broadcast_to_ws_viewer", test_aoi_broadcast_to_ws_viewer},
        {"skill_damage_broadcast", test_skill_damage_broadcast},
        {"lua_intent_push_loop", test_lua_intent_push_loop},
        {"uplink_duplicate_frames_gated", test_uplink_duplicate_frames_gated},
        {"corrupt_body_frame_disconnects_session", test_corrupt_body_frame_disconnects_session},
        {"base_forward_via_directory_endpoint", test_base_forward_via_directory_endpoint},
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
