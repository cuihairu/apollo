// login service registration dial-client e2e (L123 dial sub-slice; contract
//   964/965, dial side):
//   register_lifecycle: first registration on the kUp transition (code 1,
//   self-report fields land in the registry + peer self-name recorded)
//   -> heartbeat re-sends are idempotent for the same incarnation (code 2)
//   -> a set_ready flip of the self-report face surfaces with the heartbeat
//   (registry ready flag flips);
//   world_kind_and_stale: World-kind registration (coexists with the Base
//   composite key); stale-incarnation clients (smaller incarnation) are
//   rejected by the admission face (code 3, accounted as-is) and the registry
//   keeps the newer incarnation;
//   config_guards: incarnation self-cast when defaulted (non-zero lands in the
//   registry), missing logical_id / unreadable route table -> start false,
//   absent peer (dead port) never links up and never fires a stray 964.
// Assertion sources of truth: the client-side state() ledger + the
// ServiceRegistry observation face (logs do not count).
// Both sides of the seam wire in real implementations (login_service_register_tests
// convention); the server self-pumps (M1ServiceRegisterServer ships a 10ms
// pump thread) and this thread pumps the client.
// The link TCP base is out of scope on Windows; the test bodies idle.
#include "login/m1_service_register_client.hpp"
#include "login/m1_service_register_server.hpp"
#include "login/service_registry.hpp"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#ifndef APOLLO_TEST_ROUTE_JSON
#define APOLLO_TEST_ROUTE_JSON ""
#endif

namespace {
#if !defined(_WIN32)

using login::kServiceKindBase;
using login::kServiceKindWorld;
using login::kServiceRegisterAccepted;
using login::kServiceRegisterAcceptedIdempotent;
using login::kServiceRegisterRejectedStaleIncarnation;

int g_failures = 0;

#define TEST_ASSERT(cond, msg)                                                     \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::cout << "FAIL: " << (msg) << " (" << #cond << ") at "             \
                      << __LINE__ << std::endl;                                    \
            ++g_failures;                                                          \
            return false;                                                          \
        }                                                                          \
    } while (0)

const char* kRouteJson = APOLLO_TEST_ROUTE_JSON;

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// Admission-side shell: registry (owned by the host) + M1 admission face
// (kernel-assigned on port 0, read back via listenPort; 10ms self-pump thread).
struct ServerEnd {
    login::ServiceRegistry registry;
    std::unique_ptr<login::M1ServiceRegisterServer> server;

    bool start() {
        login::M1ServiceRegisterConfig config;
        config.host = "127.0.0.1";
        config.port = 0;
        config.route_json = kRouteJson;
        server = login::makeM1ServiceRegisterServer(std::move(config), &registry);
        return server && server->start() && server->listenPort() != 0;
    }

    void stop() {
        if (server) {
            server->stop();
            server.reset();
        }
    }
};

login::M1ServiceRegisterClientConfig base_config(std::uint16_t port) {
    login::M1ServiceRegisterClientConfig config;
    config.login_host = "127.0.0.1";
    config.login_port = port;
    config.route_json = kRouteJson;
    config.heartbeat_ms = 100;  // Shortened heartbeat beat: the idempotent-refresh case must not wait out the 5s default
    return config;
}

std::unique_ptr<login::M1ServiceRegisterClient> make_client(
    login::M1ServiceRegisterClientConfig config) {
    auto client = login::makeM1ServiceRegisterClient(std::move(config));
    return client->start() ? std::move(client) : nullptr;
}

// Pump the client until the predicate holds (the server self-pumps; this
// thread flushes the client on a 2ms beat -- kReliable frames are flushed by
// the client pump, with replies accounted on the same face).
template <typename Pred>
bool wait_for(login::M1ServiceRegisterClient& client, Pred pred,
              int timeout_ms = 5000) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        client.pump(now_ms());
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return pred();
}

#endif // First registration (code 1) -> idempotent heartbeat refresh (code 2) -> the ready-face flip surfaces with the heartbeat.
bool test_register_lifecycle() {
#if !defined(_WIN32)
    ServerEnd login_end;
    TEST_ASSERT(login_end.start(), "server face starts");
    auto config = base_config(login_end.server->listenPort());
    // This case verifies one send and one reply on the first beat: the heartbeat is
    // relaxed to 1s -- under a 100ms beat, slow machines (macOS Debug runners)
    // can also show RTT above the beat, and the client re-sends idempotently by
    // design (attempts=2) before the first reply arrives, which would make the
    // "one send one reply" assertion a false positive. 1s is far above measured RTT.
    config.heartbeat_ms = 1000;
    config.service_kind = kServiceKindBase;
    config.logical_id = 7;
    config.incarnation = 5;  // Explicit incarnation: deterministic baseline for the idempotent / stale-incarnation cases
    config.advertise_host = "10.0.0.7";
    config.advertise_port = 9201;
    config.compat = 12345;
    config.self_name = "base-7";
    auto client = make_client(config);
    TEST_ASSERT(client != nullptr, "client starts");

    TEST_ASSERT(wait_for(*client, [&] { return client->state().replied; }),
                "first register answered");
    const auto first = client->state();
    TEST_ASSERT(first.sent && first.replied && first.accepted,
                "first register accepted");
    TEST_ASSERT(first.code == kServiceRegisterAccepted, "first register code 1");
    TEST_ASSERT(first.service_kind == kServiceKindBase && first.logical_id == 7,
                "reply echoes identity");
    TEST_ASSERT(first.attempts == 1 && first.replies == 1, "one send one reply");
    TEST_ASSERT(client->linkUp(), "link stays up");

    const auto* entry = login_end.registry.find_service(kServiceKindBase, 7);
    TEST_ASSERT(entry != nullptr, "registry holds entry");
    TEST_ASSERT(entry->incarnation == 5 && entry->host == "10.0.0.7"
                    && entry->port == 9201 && entry->compat == 12345 && entry->ready,
                "self-report fields recorded");
    TEST_ASSERT(entry->peer == "base-7", "peer self-name recorded");

    // Heartbeat re-send (100ms beat): idempotent refresh for the same incarnation (code 2)
    TEST_ASSERT(wait_for(*client, [&] { return client->state().code ==
                                              kServiceRegisterAcceptedIdempotent; }),
                "heartbeat re-register idempotent (code 2)");
    TEST_ASSERT(client->state().accepted, "idempotent refresh accepted");
    TEST_ASSERT(client->state().attempts >= 2, "heartbeat resent 964");

    // The ready-face flip surfaces with the next heartbeat (the registry's
    // self-report face refreshes wholesale): the sync point must be pinned to
    // "the first 964 after set_ready" -- reply counts advance in parallel (when a
    // reply arrives late, beats sent before set_ready are still being counted),
    // so counting beats does not identify the target beat. Record the send ledger
    // after set_ready; the next beat (send N+1) is the first ready=0 beat; the
    // link is kReliable ordered, so the client receiving its reply means the
    // admission face has refreshed the registry wholesale.
    client->set_ready(false);
    const auto attempts_before = client->state().attempts;
    TEST_ASSERT(wait_for(*client, [&] {
                    return client->state().replies >= attempts_before + 1;
                }),
                "ready flip carried by next heartbeat");
    const auto* flipped = login_end.registry.find_service(kServiceKindBase, 7);
    TEST_ASSERT(flipped != nullptr && !flipped->ready,
                "ready flip lands in registry");

    client->stop();
    login_end.stop();
    return true;
#else
    std::cout << "SKIP (windows: link tcp base posix only)" << std::endl;
    return true;
#endif
}

// World-kind registration + a stale-incarnation client rejected (code 3 accounted as-is; the registry is not downgraded).
bool test_world_kind_and_stale() {
#if !defined(_WIN32)
    ServerEnd login_end;
    TEST_ASSERT(login_end.start(), "server face starts");
    auto config = base_config(login_end.server->listenPort());
    config.service_kind = kServiceKindWorld;
    config.logical_id = 3;
    config.incarnation = 9;
    config.advertise_host = "10.0.0.3";
    config.advertise_port = 9101;
    config.self_name = "world-3";
    auto fresh = make_client(config);
    TEST_ASSERT(fresh != nullptr, "fresh world client starts");
    TEST_ASSERT(wait_for(*fresh, [&] { return fresh->state().replied; }),
                "fresh world register answered");
    TEST_ASSERT(fresh->state().accepted
                    && fresh->state().code == kServiceRegisterAccepted,
                "world register accepted (code 1)");
    TEST_ASSERT(fresh->state().service_kind == kServiceKindWorld,
                "world kind echoed");

    // Stale-incarnation client (incarnation 8 < 9): rejected by the admission face, accounted as-is on the client
    auto stale_config = config;
    stale_config.incarnation = 8;
    stale_config.self_name = "world-3-old";
    auto stale = make_client(stale_config);
    TEST_ASSERT(stale != nullptr, "stale client starts");
    TEST_ASSERT(wait_for(*stale, [&] { return stale->state().replied; }),
                "stale register answered");
    TEST_ASSERT(!stale->state().accepted
                    && stale->state().code
                           == kServiceRegisterRejectedStaleIncarnation,
                "stale incarnation rejected (code 3)");
    const auto* entry = login_end.registry.find_service(kServiceKindWorld, 3);
    TEST_ASSERT(entry != nullptr && entry->incarnation == 9
                    && entry->peer == "world-3",
                "stale rejection keeps fresh entry");

    // Composite-key coexistence: World 3 and Base 7 live in two namespaces that never overwrite each other
    auto base_cfg = base_config(login_end.server->listenPort());
    base_cfg.service_kind = kServiceKindBase;
    base_cfg.logical_id = 7;
    base_cfg.incarnation = 1;
    base_cfg.self_name = "base-7";
    auto base_client = make_client(base_cfg);
    TEST_ASSERT(base_client != nullptr, "base client starts");
    TEST_ASSERT(wait_for(*base_client, [&] { return base_client->state().replied; }),
                "base register answered");
    TEST_ASSERT(login_end.registry.registered_service_count() == 2,
                "kind namespaces coexist");

    fresh->stop();
    stale->stop();
    base_client->stop();
    login_end.stop();
    return true;
#else
    std::cout << "SKIP (windows: link tcp base posix only)" << std::endl;
    return true;
#endif
}

// Config guards and absent peer: incarnation self-cast, missing field refuses startup, unreadable route table refuses startup, dead port sends nothing.
bool test_config_guards() {
#if !defined(_WIN32)
    ServerEnd login_end;
    TEST_ASSERT(login_end.start(), "server face starts");

    // Incarnation self-cast when defaulted: lands non-zero in the registry (precondition for the "must increase across restarts" ruling)
    auto config = base_config(login_end.server->listenPort());
    config.service_kind = kServiceKindBase;
    config.logical_id = 11;
    config.self_name = "base-11";
    auto client = make_client(config);
    TEST_ASSERT(client != nullptr, "client with self-cast incarnation starts");
    TEST_ASSERT(wait_for(*client, [&] { return client->state().replied; }),
                "self-cast register answered");
    const auto* entry = login_end.registry.find_service(kServiceKindBase, 11);
    TEST_ASSERT(entry != nullptr && entry->incarnation != 0,
                "self-cast incarnation lands non-zero");
    client->stop();

    // Missing logical_id: refuses startup (no implicit fallback)
    auto no_id = base_config(login_end.server->listenPort());
    no_id.service_kind = kServiceKindBase;
    TEST_ASSERT(!login::makeM1ServiceRegisterClient(no_id)->start(),
                "missing logical_id refused");

    // Unreadable route table: refuses startup
    auto bad_route = base_config(login_end.server->listenPort());
    bad_route.service_kind = kServiceKindBase;
    bad_route.logical_id = 12;
    bad_route.route_json = "/nonexistent/route.json";
    TEST_ASSERT(!login::makeM1ServiceRegisterClient(bad_route)->start(),
                "unreadable route table refused");

    // Absent peer (nothing listening on port 1): the link never goes up and no stray 964 is sent (sent only on the kUp transition)
    auto dead = base_config(1);
    dead.service_kind = kServiceKindBase;
    dead.logical_id = 13;
    dead.self_name = "base-13";
    auto dead_client = make_client(dead);
    TEST_ASSERT(dead_client != nullptr, "dead-dial client starts");
    const auto t0 = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(400)) {
        dead_client->pump(now_ms());
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    TEST_ASSERT(!dead_client->linkUp(), "dead dial never links up");
    TEST_ASSERT(!dead_client->state().sent, "no 964 sent while link down");
    TEST_ASSERT(dead_client->state().attempts == 0, "no send attempts recorded");
    dead_client->stop();

    login_end.stop();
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
        {"register_lifecycle", test_register_lifecycle},
        {"world_kind_and_stale", test_world_kind_and_stale},
        {"config_guards", test_config_guards},
    };
    int failed = 0;
    for (const auto& c : cases) {
        if (!c.fn()) {
            std::cout << "CASE FAILED: " << c.name << std::endl;
            ++failed;
        }
    }
    if (failed == 0) {
        std::cout << "LoginServiceRegisterClientTests: all "
                  << (sizeof(cases) / sizeof(cases[0])) << " cases passed"
                  << std::endl;
        return 0;
    }
    std::cout << "LoginServiceRegisterClientTests: " << failed << " case(s) failed"
              << std::endl;
    return 1;
}
