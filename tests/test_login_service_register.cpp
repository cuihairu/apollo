// login service registration admission-face e2e (L123 service directory first
//   slice; contracts 964/965):
//   lifecycle: first registration accepted (code 1, self-report fields land in
//   the registry + peer self-name recorded) -> kind/logical-ID composite-key
//   coexistence (Base 7 and World 7 in two non-overwriting namespaces) ->
//   idempotent refresh for the same incarnation (code 2, self-report face
//   updated wholesale) -> newer incarnation replaces (code 1) -> stale
//   incarnation rejected (code 3, registry keeps the newer incarnation) ->
//   a second dial peer coexists (peer names accounted separately);
//   invalid: logical_id=0 / incarnation=0 / unknown kind explicitly rejected
//   (code 4, nothing lands in the registry), request_id=0 reserved (no reply,
//   no registration);
//   malformed: truncated-frame rejection counted (registry untouched;
//   rejection does not block the link);
//   expiry: registrations past the heartbeat-expiry window are removed from
//   the directory (heartbeat failure window), re-registration re-enters via
//   the first-registration path, window 0 disables sweeping.
// Assertion sources of truth: 965 reply contents + the ServiceRegistry
// observation face (logs do not count).
// Real implementations wire directly into the seam (login_m1_admission_tests
// convention); the server self-pumps (M1ServiceRegisterServer ships a 10ms
// pump thread) and this thread pumps the dial side.
// The link TCP base is out of scope on Windows; the test bodies idle.
#include "login/m1_service_register_server.hpp"
#include "login/service_registry.hpp"
#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"

#include <chrono>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef APOLLO_TEST_ROUTE_JSON
#define APOLLO_TEST_ROUTE_JSON ""
#endif

namespace {
#if !defined(_WIN32)

namespace link = apollo::net::link;
namespace wire = apollo::net::wire;
using login::kServiceRegisterAccepted;
using login::kServiceRegisterAcceptedIdempotent;
using login::kServiceRegisterRejectedInvalid;
using login::kServiceRegisterRejectedStaleIncarnation;
using login::kServiceKindBase;
using login::kServiceKindWorld;
using apollo::contract::gen::MsgId;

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

constexpr std::uint16_t kRequestId = static_cast<std::uint16_t>(MsgId::service_register_request);
constexpr std::uint16_t kReplyId = static_cast<std::uint16_t>(MsgId::service_register_reply);
const char* kRouteJson = APOLLO_TEST_ROUTE_JSON;

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// 965 reply ledger (written by the dial-side dispatcher; this thread's pump is the sole writer -- serialized, lock-free)
struct ServiceReply {
    bool accepted = false;
    std::int32_t code = 0;
    std::int32_t service_kind = 0;
    std::uint64_t logical_id = 0;
    std::string detail;
};

// Dial-side projection: the service process -> the login service registration
// admission face (bare 964 upstream, 965 accounted by request_id). The
// self-name is configurable (cases with multiple coexisting dial peers must
// use distinct names -- replies are routed by name and registry peer entries
// are accounted separately).
struct LinkEnd {
    std::unique_ptr<link::RouteTable> table;
    std::unique_ptr<link::LinkManager> manager;
    std::map<std::uint64_t, ServiceReply> replies;

    bool start(std::uint16_t port, const char* self_name) {
        table = std::make_unique<link::RouteTable>();
        std::ifstream in(kRouteJson, std::ios::binary);
        if (!in) {
            return false;
        }
        std::ostringstream buffer;
        buffer << in.rdbuf();
        if (!link::load_route_table_json(buffer.str(), *table)) {
            return false;
        }
        link::LinkManagerConfig mc;
        mc.self_name = self_name;
        mc.route_version = link::route_version_from_hash(table->schema_hash());
        manager = std::make_unique<link::LinkManager>(mc);

        link::EndpointConfig ep;
        ep.name = "login";
        ep.host = "127.0.0.1";
        ep.port = port;
        ep.role = link::EndpointRole::kActive;
        if (!manager->add_endpoint(ep)) {
            return false;
        }
        auto& dispatcher = manager->link("login")->dispatcher();
        dispatcher.set_route_table(table.get());
        dispatcher.allow_domain("internal");
        dispatcher.set_handler(
            kReplyId, [this](std::uint16_t, const std::uint8_t* data, std::size_t size) {
                std::vector<wire::FieldValue> fields;
                if (!wire::decode_payload(kReplyId, data, size, fields) ||
                    fields.size() != 6) {
                    return;
                }
                ServiceReply r;
                r.accepted = fields[1].integer != 0;
                r.code = static_cast<std::int32_t>(fields[2].integer);
                r.service_kind = static_cast<std::int32_t>(fields[3].integer);
                r.logical_id = static_cast<std::uint64_t>(fields[4].integer);
                r.detail = fields[5].text;
                replies[static_cast<std::uint64_t>(fields[0].integer)] = std::move(r);
            });
        return true;
    }

    void pump() { manager->pump(now_ms()); }

    bool up() { return manager->link("login")->state() == link::LinkState::kUp; }

    bool send_register(std::uint64_t request_id, std::int32_t kind,
                       std::uint64_t logical_id, std::uint64_t incarnation,
                       const std::string& host, std::int32_t port,
                       std::int64_t compat, bool ready) {
        std::vector<wire::FieldValue> f(8);
        f[0].integer = static_cast<std::int64_t>(request_id);
        f[1].integer = kind;
        f[2].integer = static_cast<std::int64_t>(logical_id);
        f[3].integer = static_cast<std::int64_t>(incarnation);
        f[4].text = host;
        f[5].integer = port;
        f[6].integer = compat;
        f[7].integer = ready ? 1 : 0;
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kRequestId, f, payload)) {
            return false;
        }
        return manager->link("login")
                   ->send(kRequestId, payload.data(), payload.size(),
                          link::SendClass::kReliable) == link::SendCode::kAccepted;
    }

    // Truncated frame: a valid 964 payload is cut short (decode must fail -> the server counts a rejection).
    bool send_truncated_register(std::uint64_t request_id) {
        std::vector<wire::FieldValue> f(8);
        f[0].integer = static_cast<std::int64_t>(request_id);
        f[1].integer = kServiceKindBase;
        f[2].integer = 7;
        f[3].integer = 1;
        f[4].text = "127.0.0.1";
        f[5].integer = 9301;
        f[6].integer = 12345;
        f[7].integer = 1;
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kRequestId, f, payload)) {
            return false;
        }
        payload.resize(payload.size() / 2);  // Truncation -> decode fails
        return manager->link("login")
                   ->send(kRequestId, payload.data(), payload.size(),
                          link::SendClass::kReliable) == link::SendCode::kAccepted;
    }
};

// Admission-side shell: registry (owned by the host) + M1 admission face
// (kernel-assigned on port 0, read back via listenPort).
struct ServerEnd {
    login::ServiceRegistry registry;
    std::unique_ptr<login::M1ServiceRegisterServer> server;

    bool start(std::uint64_t heartbeat_timeout_ms = 15000) {
        login::M1ServiceRegisterConfig config;
        config.host = "127.0.0.1";
        config.port = 0;
        config.route_json = kRouteJson;
        config.heartbeat_timeout_ms = heartbeat_timeout_ms;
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

// Dial setup: the dial-side 964 control plane dials the admission endpoint and waits for the link to go up.
bool dial(ServerEnd& server, LinkEnd& end, const char* self_name) {
    if (!end.start(server.server->listenPort(), self_name)) {
        return false;
    }
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!end.up()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        end.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

// Single 964 send + 965 wait (correlated by request_id). Cases expecting no
// reply (request_id=0 reserved) rely on timeout to fail (return false).
bool register_roundtrip(LinkEnd& end, std::uint64_t request_id, std::int32_t kind,
                        std::uint64_t logical_id, std::uint64_t incarnation,
                        const std::string& host, std::int32_t port,
                        std::int64_t compat, bool ready, ServiceReply& out,
                        int timeout_ms = 5000) {
    if (!end.send_register(request_id, kind, logical_id, incarnation, host, port,
                           compat, ready)) {
        return false;
    }
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        end.pump();
        const auto it = end.replies.find(request_id);
        if (it != end.replies.end()) {
            out = it->second;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

// Rejection counts converge (kReliable frames are flushed by the dial-side pump; the server runs a 10ms pump beat).
bool wait_rejected(ServerEnd& server, LinkEnd& end, std::uint64_t expect) {
    for (int i = 0; i < 500; ++i) {
        if (server.server->rejectedFrames() >= expect) {
            return true;
        }
        end.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

#endif // !_WIN32

bool test_register_lifecycle() {
#if !defined(_WIN32)
    ServerEnd login;
    TEST_ASSERT(login.start(), "register face starts");
    LinkEnd base;
    TEST_ASSERT(dial(login, base, "base-x"), "base dials in");

    ServiceReply r;
    TEST_ASSERT(register_roundtrip(base, 1, kServiceKindBase, 7, 1, "10.0.0.7",
                                   9301, 12345, true, r),
                "first register answered");
    TEST_ASSERT(r.accepted && r.code == kServiceRegisterAccepted,
                "first register accepted (code 1)");
    TEST_ASSERT(r.service_kind == kServiceKindBase && r.logical_id == 7,
                "reply echoes kind and logical id");
    const auto* e = login.registry.find_service(kServiceKindBase, 7);
    TEST_ASSERT(e != nullptr, "base entry recorded");
    TEST_ASSERT(e->incarnation == 1 && e->host == "10.0.0.7" && e->port == 9301 &&
                    e->compat == 12345 && e->ready,
                "self-report fields recorded");
    TEST_ASSERT(e->peer == "base-x", "peer self-name recorded");
    TEST_ASSERT(login.registry.registered_service_count() == 1, "one entry");

    // Kind / logical-ID composite key: World 7 and Base 7 coexist in two namespaces that never overwrite each other
    LinkEnd world;
    TEST_ASSERT(dial(login, world, "world-y"), "world dials in");
    TEST_ASSERT(register_roundtrip(world, 2, kServiceKindWorld, 7, 1, "10.0.0.8",
                                   9302, 67890, true, r),
                "world register answered");
    TEST_ASSERT(r.accepted && r.code == kServiceRegisterAccepted,
                "world register accepted (namespace separation)");
    TEST_ASSERT(login.registry.registered_service_count() == 2, "two entries");
    TEST_ASSERT(login.registry.find_service(kServiceKindWorld, 7) != nullptr &&
                    login.registry.find_service(kServiceKindWorld, 7)->peer ==
                        "world-y",
                "world entry peer separated");
    TEST_ASSERT(login.registry.find_service(kServiceKindBase, 7)->peer == "base-x",
                "base entry untouched by world register");

    // Idempotent refresh for the same incarnation: the self-report face is updated wholesale (host/ready replaced)
    TEST_ASSERT(register_roundtrip(base, 3, kServiceKindBase, 7, 1, "10.0.0.70",
                                   9310, 12345, false, r),
                "re-register answered");
    TEST_ASSERT(r.accepted && r.code == kServiceRegisterAcceptedIdempotent,
                "same incarnation idempotent (code 2)");
    e = login.registry.find_service(kServiceKindBase, 7);
    TEST_ASSERT(e->host == "10.0.0.70" && e->port == 9310 && !e->ready,
                "self-report refreshed");
    TEST_ASSERT(login.registry.registered_service_count() == 2,
                "idempotent refresh adds no entry");

    // Newer incarnation replaces (generation after a restart)
    TEST_ASSERT(register_roundtrip(base, 4, kServiceKindBase, 7, 2, "10.0.0.7",
                                   9301, 12345, true, r),
                "new incarnation answered");
    TEST_ASSERT(r.accepted && r.code == kServiceRegisterAccepted,
                "new incarnation replaces (code 1)");
    TEST_ASSERT(login.registry.find_service(kServiceKindBase, 7)->incarnation == 2,
                "entry holds new incarnation");

    // Stale incarnation rejected (cannot overwrite)
    TEST_ASSERT(register_roundtrip(base, 5, kServiceKindBase, 7, 1, "10.0.0.7",
                                   9301, 12345, true, r),
                "stale incarnation answered");
    TEST_ASSERT(!r.accepted && r.code == kServiceRegisterRejectedStaleIncarnation,
                "stale incarnation rejected (code 3)");
    e = login.registry.find_service(kServiceKindBase, 7);
    TEST_ASSERT(e->incarnation == 2 && e->host == "10.0.0.7",
                "stale rejection keeps fresh entry");
    TEST_ASSERT(login.registry.registered_service_count() == 2,
                "stale rejection adds no entry");
    return true;
#else
    std::cout << "SKIP (windows: link tcp base posix only)" << std::endl;
    return true;
#endif
}

bool test_register_invalid() {
#if !defined(_WIN32)
    ServerEnd login;
    TEST_ASSERT(login.start(), "register face starts");
    LinkEnd base;
    TEST_ASSERT(dial(login, base, "base-x"), "base dials in");

    ServiceReply r;
    TEST_ASSERT(register_roundtrip(base, 1, kServiceKindBase, 0, 1, "127.0.0.1",
                                   9301, 0, true, r),
                "logical_id=0 answered");
    TEST_ASSERT(!r.accepted && r.code == kServiceRegisterRejectedInvalid,
                "logical_id=0 rejected (code 4)");
    TEST_ASSERT(register_roundtrip(base, 2, kServiceKindBase, 7, 0, "127.0.0.1",
                                   9301, 0, true, r),
                "incarnation=0 answered");
    TEST_ASSERT(!r.accepted && r.code == kServiceRegisterRejectedInvalid,
                "incarnation=0 rejected (code 4)");
    TEST_ASSERT(register_roundtrip(base, 3, 5, 7, 1, "127.0.0.1", 9301, 0, true,
                                   r),
                "unknown kind answered");
    TEST_ASSERT(!r.accepted && r.code == kServiceRegisterRejectedInvalid,
                "unknown kind rejected (code 4)");
    TEST_ASSERT(login.registry.registered_service_count() == 0,
                "invalid registers add no entry");

    // request_id=0 reserved: no reply and no registration (timeout failing is the pass condition)
    TEST_ASSERT(!register_roundtrip(base, 0, kServiceKindBase, 7, 1, "127.0.0.1",
                                    9301, 0, true, r, 500),
                "request_id=0 reserved: no reply");
    TEST_ASSERT(login.registry.registered_service_count() == 0,
                "request_id=0 adds no entry");
    return true;
#else
    std::cout << "SKIP (windows: link tcp base posix only)" << std::endl;
    return true;
#endif
}

bool test_register_malformed() {
#if !defined(_WIN32)
    ServerEnd login;
    TEST_ASSERT(login.start(), "register face starts");
    LinkEnd base;
    TEST_ASSERT(dial(login, base, "base-x"), "base dials in");

    TEST_ASSERT(base.send_truncated_register(1), "truncated frame sent");
    TEST_ASSERT(wait_rejected(login, base, 1),
                "truncated frame counted as rejected");
    TEST_ASSERT(login.registry.registered_service_count() == 0,
                "rejected frame touches no entry");

    // A rejection does not block the link: later valid registrations are admitted as usual
    ServiceReply r;
    TEST_ASSERT(register_roundtrip(base, 2, kServiceKindBase, 7, 1, "127.0.0.1",
                                   9301, 0, true, r),
                "valid register after rejection answered");
    TEST_ASSERT(r.accepted && r.code == kServiceRegisterAccepted,
                "valid register accepted after rejected frame");
    TEST_ASSERT(login.server->rejectedFrames() == 1, "reject count stays at one");
    return true;
#else
    std::cout << "SKIP (windows: link tcp base posix only)" << std::endl;
    return true;
#endif
}

// Heartbeat-expiry window (L123 heartbeat-failure slice): registrations past
// the window are removed from the directory -- the directory only registers
// addressable live services; re-registration re-enters via the first-
// registration path (the admission idempotence ruling still applies); window
// 0 disables sweeping (registry-only usage; entries do not vanish on silence).
bool test_register_expiry() {
#if !defined(_WIN32)
    ServerEnd login;
    TEST_ASSERT(login.start(200), "register face starts (window 200ms)");
    LinkEnd base;
    TEST_ASSERT(dial(login, base, "base-x"), "base dials in");

    ServiceReply r;
    TEST_ASSERT(register_roundtrip(base, 1, kServiceKindBase, 7, 1, "10.0.0.7",
                                   9301, 0, true, r),
                "register answered");
    TEST_ASSERT(r.accepted && r.code == kServiceRegisterAccepted,
                "register accepted before expiry");
    TEST_ASSERT(login.registry.find_service(kServiceKindBase, 7) != nullptr,
                "entry present before expiry");

    // Stop heartbeating until past the window (this side sends no more 964; the server sweeps on its 10ms self-pump; margin guards against CI load)
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    TEST_ASSERT(login.registry.find_service(kServiceKindBase, 7) == nullptr,
                "silent entry swept out of directory");
    TEST_ASSERT(login.registry.registered_service_count() == 0,
                "directory empty after sweep");
    TEST_ASSERT(login.registry.expired_total() == 1, "expiry observable once");

    // Re-register (same incarnation): the directory entry is gone -- first-registration path (code 1), the entry re-enters
    TEST_ASSERT(register_roundtrip(base, 2, kServiceKindBase, 7, 1, "10.0.0.7",
                                   9301, 0, true, r),
                "re-register after expiry answered");
    TEST_ASSERT(r.accepted && r.code == kServiceRegisterAccepted,
                "re-register after expiry is fresh (code 1)");
    TEST_ASSERT(login.registry.find_service(kServiceKindBase, 7) != nullptr,
                "entry back in directory");

    // Window 0 = no sweeping: heartbeats stop for the same window length and the entry is retained
    ServerEnd frozen;
    TEST_ASSERT(frozen.start(0), "register face starts (window off)");
    LinkEnd world;
    TEST_ASSERT(dial(frozen, world, "world-y"), "world dials in");
    TEST_ASSERT(register_roundtrip(world, 1, kServiceKindWorld, 3, 1, "10.0.0.3",
                                   9101, 0, true, r),
                "window-off register answered");
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    TEST_ASSERT(frozen.registry.find_service(kServiceKindWorld, 3) != nullptr,
                "window off keeps silent entry");
    TEST_ASSERT(frozen.registry.expired_total() == 0, "window off sweeps nothing");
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
        {"register_invalid", test_register_invalid},
        {"register_malformed", test_register_malformed},
        {"register_expiry", test_register_expiry},
    };
    int failed = 0;
    for (const auto& c : cases) {
        if (!c.fn()) {
            std::cout << "CASE FAILED: " << c.name << std::endl;
            ++failed;
        }
    }
    if (failed == 0) {
        std::cout << "LoginServiceRegisterTests: all "
                  << (sizeof(cases) / sizeof(cases[0])) << " cases passed"
                  << std::endl;
        return 0;
    }
    std::cout << "LoginServiceRegisterTests: " << failed << " case(s) failed"
              << std::endl;
    return 1;
}
