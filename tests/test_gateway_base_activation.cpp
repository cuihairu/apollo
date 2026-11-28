// gateway Base activation surface acceptance (L53 login-chain third link: Base activation via database).
//
// After authenticateSession admission passes, two hops through the Base PlayerStore M1 acceptance surface -
// PlayerActivate (database loads the Anchor) + PlayerBindSession (session id and gateway
// identity written into SessionBinding):
//   1. Seed a profile -> authentication succeeds -> anchor placed (AvatarState Online) + SessionBinding
//      written (session_id = gateway session id, gateway_id = process identity);
//   2. Player with no profile -> authentication rejected (surface present = error visible, no pass-through without authoritative confirmation), the gateway
//      session is not bound to a player;
//   3. Surface off (baseM1Port = 0) -> fallback tolerant surface: bind the player once admission passes (legacy semantics retained);
//   4. Surface configured but unreachable (dead port) -> authentication rejected (absent transport does not escalate to permission).
// Windows: the link M1 base is not part of the batch; the test body is a no-op.

#include "gateway/gateway_server.hpp"
#include "player_store/player_store.hpp"
#include "store_host.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#define TEST_ASSERT(cond, msg) \
    do { \
        if (!(cond)) { \
            std::cerr << "  FAILED: " << msg << " at line " << __LINE__ << std::endl; \
            return false; \
        } \
    } while (0)

#ifndef APOLLO_TEST_ROUTE_JSON
#define APOLLO_TEST_ROUTE_JSON ""
#endif

namespace {

#if !defined(_WIN32)

// Bare spinning always flakes on macOS CI: the retry loop sleeps >=2 ms per tick.
const auto kTick = std::chrono::milliseconds(2);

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

// Idle-port probe (the dead-port case needs a local port with no listener).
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
        ("apollo-gateway-base-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ~TemporaryDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

// Base-side acceptance surface host (StoreHost is store-only - no reporting surface, same business wire surface).
player_store::PlayerStoreConfig base_store_config(const std::filesystem::path& dir) {
    player_store::PlayerStoreConfig config;
    config.host = "127.0.0.1";
    config.m1Enabled = true;
    config.m1Port = 0;  // Kernel-assigned (read back via the gateway dial surface)
    config.m1SelfName = "base";
    config.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    config.dataDir = (dir / "players").string();
    config.journalPath = (dir / "journal/persist.log").string();
    return config;
}

gateway::GatewayConfig gateway_config() {
    gateway::GatewayConfig config;
    config.host = "127.0.0.1";
    config.port = 0;  // Client ingress kernel-assigned (this surface does not depend on client traffic)
    config.sessionTimeoutMs = 600000;      // Heartbeat timeout does not interfere
    config.heartbeatCheckIntervalMs = 50;
    config.controlM1Port = 0;              // Drain control surface disabled
    config.worldM1RouteJson = APOLLO_TEST_ROUTE_JSON;
    config.gatewayId = 77;                 // Identity raised on bind (assertion surface)
    return config;
}

bool activate_and_bind_on_auth() {
    TemporaryDirectory files;

    StoreHost base(base_store_config(files.path), 0, 0, 0, 0);
    TEST_ASSERT(base.store->m1_listen_port() != 0, "base face did not listen");
    TEST_ASSERT(base.store->adoptPlayer(7, "", 0, 0, 2), "seed player 7 profile");

    auto config = gateway_config();
    config.baseM1Host = "127.0.0.1";
    config.baseM1Port = base.store->m1_listen_port();
    gateway::GatewayServer server(config);
    server.start();

    const auto session_id = server.createPendingSession("127.0.0.1", 40001);
    TEST_ASSERT(session_id != 0, "pending session created");
    TEST_ASSERT(wait_until([&] { return server.baseActivationReady(); }, 3000),
                "base activation link up");

    TEST_ASSERT(server.authenticateSession(session_id, 7, "ticket"),
                "auth accepted with base activation leg");

    const auto avatar = base.store->findAvatar(7);
    TEST_ASSERT(avatar != nullptr, "avatar loaded at base");
    TEST_ASSERT(avatar->state() == apollo::game::base::AvatarState::Online,
                "avatar online after bind");
    TEST_ASSERT(avatar->session_binding().is_bound(), "session binding written");
    TEST_ASSERT(avatar->session_binding().session_id == session_id,
                "binding carries gateway session id");
    TEST_ASSERT(avatar->session_binding().gateway_id == config.gatewayId,
                "binding carries gateway process id");

    // Repeated authentication for the same session (idempotent re-entry): reactivation does not lower the generation, rebinding the same id does not fail.
    TEST_ASSERT(server.authenticateSession(session_id, 7, "ticket"),
                "re-auth on same session still accepted");

    server.stop();
    return true;
}

bool unknown_player_rejected() {
    TemporaryDirectory files;

    StoreHost base(base_store_config(files.path), 0, 0, 0, 0);
    TEST_ASSERT(base.store->m1_listen_port() != 0, "base face did not listen");
    // Seed player 8; player 999 has no profile - nothing to load on activation.

    auto config = gateway_config();
    config.baseM1Host = "127.0.0.1";
    config.baseM1Port = base.store->m1_listen_port();
    gateway::GatewayServer server(config);
    server.start();

    const auto session_id = server.createPendingSession("127.0.0.1", 40002);
    TEST_ASSERT(wait_until([&] { return server.baseActivationReady(); }, 3000),
                "base activation link up");

    TEST_ASSERT(!server.authenticateSession(session_id, 999, "ticket"),
                "auth without base profile must be rejected");

    // After rejection the session is not bound to a player (the full retry/switch-id path remains available).
    const auto session = server.findClientEndpoint(session_id);
    (void)session;
    TEST_ASSERT(server.getSessionCount() == 1, "rejected session stays pending");

    // The same gateway can still authenticate a player with a profile (a rejection does not pollute the surface).
    TEST_ASSERT(base.store->adoptPlayer(8, "", 0, 0, 2), "seed player 8 profile");
    const auto second = server.createPendingSession("127.0.0.1", 40003);
    TEST_ASSERT(server.authenticateSession(second, 8, "ticket"),
                "auth for profiled player still accepted");

    server.stop();
    return true;
}

bool face_off_degrades() {
    TemporaryDirectory files;

    StoreHost base(base_store_config(files.path), 0, 0, 0, 0);
    TEST_ASSERT(base.store->m1_listen_port() != 0, "base face did not listen");
    TEST_ASSERT(base.store->adoptPlayer(9, "", 0, 0, 2), "seed player 9 profile");

    // baseM1Port = 0: surface off (legacy semantics - bind the player once admission passes, no Base-side landing).
    auto config = gateway_config();
    config.baseM1Port = 0;
    gateway::GatewayServer server(config);
    server.start();

    const auto session_id = server.createPendingSession("127.0.0.1", 40004);
    TEST_ASSERT(server.authenticateSession(session_id, 9, "ticket"),
                "face off keeps tolerant auth path");
    TEST_ASSERT(!server.baseActivationReady(), "no base face when port is 0");

    server.stop();
    return true;
}

bool unreachable_face_failclosed() {
    auto config = gateway_config();
    const auto dead_port = probe_free_port();
    TEST_ASSERT(dead_port != 0, "dead port probe failed");
    config.baseM1Host = "127.0.0.1";
    config.baseM1Port = dead_port;  // Confirmed no listener: surface present but unreachable
    gateway::GatewayServer server(config);
    server.start();

    const auto session_id = server.createPendingSession("127.0.0.1", 40005);
    // The link never comes Up (backed-off reconnect in progress) - authentication must reject within the synchronous wait limit.
    TEST_ASSERT(!server.authenticateSession(session_id, 7, "ticket"),
                "unreachable base face must fail closed");

    server.stop();
    return true;
}

// audit M1 regression: ownership of the Base forwarding surface and stop draining.
//   First half: after binding a player, forward one frame via forwardToBaseApp (the routing client's shared ownership is recorded and the
//   forwarding acceptance counter advances);
//   Second half (the crux): stop must remove the Base forwarding callback - after shutdown, forwardToBaseApp
//   drops lazily (face absent) and no longer enters the host acceptance surface (before the fix it would create a new routing client and push
//   the acceptance counter one more step, letting the client pump thread escape shutdown draining).
bool base_forward_stop_drains_callbacks() {
    TemporaryDirectory files;

    StoreHost base(base_store_config(files.path), 0, 0, 0, 0);
    TEST_ASSERT(base.store->m1_listen_port() != 0, "base face did not listen");
    TEST_ASSERT(base.store->adoptPlayer(11, "", 0, 0, 2), "seed player 11 profile");

    auto config = gateway_config();
    config.baseM1Host = "127.0.0.1";
    config.baseM1Port = base.store->m1_listen_port();
    gateway::GatewayServer server(config);
    server.start();

    const auto session_id = server.createPendingSession("127.0.0.1", 40006);
    TEST_ASSERT(wait_until([&] { return server.baseActivationReady(); }, 3000),
                "base activation link up");
    TEST_ASSERT(server.authenticateSession(session_id, 11, "ticket"),
                "auth accepted with base activation leg");

    // The resolution surface points to the same Base acceptance endpoint (forwarding uses a separate routing-client surface).
    const std::string endpoint =
        "127.0.0.1:" + std::to_string(base.store->m1_listen_port());
    server.setBaseResolver(
        [&endpoint](uint64_t) { return std::optional<std::string>(endpoint); });

    const std::vector<uint8_t> frame{'p', 'i', 'n', 'g'};
    server.messageRouter()->forwardToBaseApp(session_id, frame);
    TEST_ASSERT(server.baseForwardResolves() == 1, "forward resolved once");
    TEST_ASSERT(server.baseForwardRejections() == 0, "no rejection on live face");

    server.stop();

    // Forwarding after shutdown must be lazy: the acceptance counter must not advance again (it was 2 here before the fix).
    server.messageRouter()->forwardToBaseApp(session_id, frame);
    TEST_ASSERT(server.baseForwardResolves() == 1,
                "post-stop forward is inert (callback face drained)");
    TEST_ASSERT(server.baseForwardRejections() == 0, "post-stop forward drops silently");

    return true;
}

// audit M1 regression: concurrent forwarding x stop draining must not leave dangling references. The forwarding thread keeps using the routing-client
// surface (an escaped copy from the raw-pointer era, outside the lock) while the main thread stops mid-flight - under shared ownership the peer's table teardown
// leaves nothing dangling; the san build uses this case as a UAF probe.
bool stop_racing_base_forward_stays_memory_safe() {
    TemporaryDirectory files;

    StoreHost base(base_store_config(files.path), 0, 0, 0, 0);
    TEST_ASSERT(base.store->m1_listen_port() != 0, "base face did not listen");
    TEST_ASSERT(base.store->adoptPlayer(12, "", 0, 0, 2), "seed player 12 profile");

    auto config = gateway_config();
    config.baseM1Host = "127.0.0.1";
    config.baseM1Port = base.store->m1_listen_port();
    gateway::GatewayServer server(config);
    server.start();

    const auto session_id = server.createPendingSession("127.0.0.1", 40007);
    TEST_ASSERT(wait_until([&] { return server.baseActivationReady(); }, 3000),
                "base activation link up");
    TEST_ASSERT(server.authenticateSession(session_id, 12, "ticket"),
                "auth accepted with base activation leg");

    const std::string endpoint =
        "127.0.0.1:" + std::to_string(base.store->m1_listen_port());
    server.setBaseResolver(
        [&endpoint](uint64_t) { return std::optional<std::string>(endpoint); });

    const std::vector<uint8_t> frame{'p', 'i', 'n', 'g'};
    std::thread forwarder([&server, &session_id, &frame]() {
        // Bare spinning always flakes on macOS CI: sleep >=2 ms per tick.
        for (int i = 0; i < 150; ++i) {
            server.messageRouter()->forwardToBaseApp(session_id, frame);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    server.stop();  // Concurrent with the forwarding thread: table teardown and out-of-lock use on the same tick
    forwarder.join();

    TEST_ASSERT(server.baseForwardResolves() >= 1, "forward face resolved before stop");
    return true;
}

#endif // !_WIN32

} // namespace

int main() {
#if defined(_WIN32)
    std::cout << "gateway base activation tests: SKIPPED (link M1 base not on Windows)\n";
    return 0;
#else
    const std::pair<const char*, bool (*)()> cases[] = {
        {"activate_and_bind_on_auth", activate_and_bind_on_auth},
        {"unknown_player_rejected", unknown_player_rejected},
        {"face_off_degrades", face_off_degrades},
        {"unreachable_face_failclosed", unreachable_face_failclosed},
        {"base_forward_stop_drains_callbacks", base_forward_stop_drains_callbacks},
        {"stop_racing_base_forward_stays_memory_safe", stop_racing_base_forward_stays_memory_safe},
    };

    int failed = 0;
    for (const auto& [name, fn] : cases) {
        std::cout << "[RUN ] " << name << std::endl;
        if (!fn()) {
            ++failed;
            std::cout << "[FAIL] " << name << std::endl;
        } else {
            std::cout << "[PASS] " << name << std::endl;
        }
    }

    if (failed == 0) {
        std::cout << "ALL GATEWAY BASE ACTIVATION TESTS PASSED" << std::endl;
        return 0;
    }
    std::cout << failed << " gateway base activation test(s) FAILED" << std::endl;
    return 1;
#endif
}
