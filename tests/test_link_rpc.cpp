// Link RPC correlation primitive tests (LinkRpcTests, P4-4 batch 0).
//
// Covers (the discipline projection of rpc_channel.hpp):
//   1. rpc_roundtrip: full-chain call_async -> poll over a TCP peer (body
//      byte-identical + monotonically increasing corr + stats on both sides);
//   2. rpc_concurrent: two in-flight requests answered out of order without
//      crossing (corr correlation isolation);
//   3. rpc_wait_then_late: with no admission face, wait times out and removes
//      the table entry -> a late reply frame is dropped as late
//      (late_replies exposes the count);
//   4. rpc_not_up: issuing on a link that is not kUp = immediate failure
//      (0 sentinel, nothing occupies the table);
//   5. rpc_bad_envelope: a field-level invalid request envelope =
//      decode_failures, no response produced.
//
// All single-threaded (the test thread pumps both ends) and call_async/poll
// run non-blocking -- wait is used only on the timeout path (no response to
// await, so no deadlock surface).

#include "apollo/net/link/interserver_link.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/link/route_table.hpp"
#include "apollo/net/link/tcp_transport.hpp"
#include "apollo/net/linkrpc/rpc_channel.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"

#include <chrono>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef APOLLO_CONTRACT_ROUTE_JSON
#define APOLLO_CONTRACT_ROUTE_JSON ""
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

namespace link = apollo::net::link;
namespace wire = apollo::net::wire;
using apollo::net::linkrpc::RpcClient;
using apollo::net::linkrpc::RpcServer;

constexpr std::uint16_t id_of(apollo::contract::gen::MsgId id) {
    return static_cast<std::uint16_t>(id);
}

bool load_table(link::RouteTable& table) {
    std::ifstream in(APOLLO_CONTRACT_ROUTE_JSON, std::ios::binary);
    if (!in) {
        std::cerr << "route json not found" << std::endl;
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return link::load_route_table_json(buffer.str(), table);
}

#if !defined(_WIN32)

// Full-chain peer: listener + connector -> InterServerLink handshake to kUp
// (the tcp pair mode of test_net_link; polls yield 2ms per beat -- the macOS
// CI contract).
struct LinkPair {
    link::RouteTable table;
    link::InterServerLink a{link::LinkConfig{"auth", 0}};
    link::InterServerLink b{link::LinkConfig{"game", 0}};

    bool bring_up() {
        if (!load_table(table)) {
            return false;
        }
        // Handshake route_version defaults equally on both ends (comparison only
        // checks equality); the dispatch route table + the internal-domain whitelist
        // are wired as they really are (940/941 pass the gate through them).
        for (link::InterServerLink* l : {&a, &b}) {
            l->dispatcher().set_route_table(&table);
            l->dispatcher().allow_domain("internal");
        }

        link::TcpListener listener;
        if (!listener.start("127.0.0.1", 0)) {
            return false;
        }
        link::TcpConnector connector;
        if (!connector.start("127.0.0.1", listener.port(), 3000, 1000)) {
            return false;
        }
        for (int i = 0; i < 200 && a.state() == link::LinkState::kIdle; ++i) {
            const std::uint64_t t = 1000 + static_cast<std::uint64_t>(i) * 5;
            connector.pump(t);
            if (auto t_a = connector.take_transport()) {
                a.attach(std::move(t_a), t);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        for (int i = 0; i < 200 && b.state() == link::LinkState::kIdle; ++i) {
            const std::uint64_t t = 1500 + static_cast<std::uint64_t>(i) * 5;
            if (auto t_b = listener.accept()) {
                b.attach(std::move(t_b), t);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        for (int i = 0;
             i < 200 && (a.state() != link::LinkState::kUp || b.state() != link::LinkState::kUp);
             ++i) {
            const std::uint64_t t = 2000 + static_cast<std::uint64_t>(i) * 5;
            a.pump(t);
            b.pump(t);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return a.state() == link::LinkState::kUp && b.state() == link::LinkState::kUp;
    }

    // Alternate pumping one beat (business-frame face: flush dequeues + reads are dispatched).
    void pump_once(std::uint64_t t) {
        a.pump(t);
        b.pump(t);
    }
};

std::vector<std::uint8_t> to_bytes(const std::string& s) {
    return std::vector<std::uint8_t>(s.begin(), s.end());
}

std::string to_string(const std::vector<std::uint8_t>& v) {
    return std::string(v.begin(), v.end());
}

bool test_rpc_roundtrip() {
    LinkPair pair;
    TEST_ASSERT(pair.bring_up(), "pair up");

    // Admission face: echoes the body with a prefix (the response body differs from the request body, so byte-identity is decidable).
    RpcServer server;
    server.install(pair.b, [](const std::uint8_t* data, std::size_t size) {
        std::vector<std::uint8_t> out{'r', ':'};
        out.insert(out.end(), data, data + size);
        return out;
    });
    RpcClient client(pair.a);

    const auto req = to_bytes("ping-1");
    const std::uint64_t corr1 = client.call_async(req);
    TEST_ASSERT(corr1 != 0, "first call accepted");
    TEST_ASSERT(client.poll(corr1) == std::nullopt, "no response before pump");

    std::optional<std::vector<std::uint8_t>> resp1;
    for (int i = 0; i < 300 && !resp1; ++i) {
        pair.pump_once(3000 + static_cast<std::uint64_t>(i) * 5);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        resp1 = client.poll(corr1);
    }
    TEST_ASSERT(resp1.has_value(), "response arrived");
    TEST_ASSERT(client.poll(corr1) == std::nullopt, "poll consumes entry");

    // Byte-identity + monotonic corr + stats.
    const std::uint64_t corr2 = client.call_async(to_bytes("ping-2"));
    TEST_ASSERT(corr2 == corr1 + 1, "corr monotonic");
    std::optional<std::vector<std::uint8_t>> resp;
    for (int i = 0; i < 300 && !resp; ++i) {
        pair.pump_once(6000 + static_cast<std::uint64_t>(i) * 5);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        resp = client.poll(corr2);
    }
    TEST_ASSERT(resp.has_value(), "second response arrived");
    TEST_ASSERT(to_string(*resp) == "r:ping-2", "body roundtrip verbatim");

    TEST_ASSERT(server.stats().requests == 2, "server served two");
    TEST_ASSERT(server.stats().decode_failures == 0, "no decode failures");
    TEST_ASSERT(client.stats().responses == 2, "client got two");
    TEST_ASSERT(client.stats().late_replies == 0, "no late replies");
    return true;
}

bool test_rpc_concurrent() {
    LinkPair pair;
    TEST_ASSERT(pair.bring_up(), "pair up");

    RpcServer server;
    server.install(pair.b, [](const std::uint8_t* data, std::size_t size) {
        std::vector<std::uint8_t> out{'#'};
        out.insert(out.end(), data, data + size);
        return out;
    });
    RpcClient client(pair.a);

    const std::uint64_t c1 = client.call_async(to_bytes("one"));
    const std::uint64_t c2 = client.call_async(to_bytes("two"));
    TEST_ASSERT(c1 != 0 && c2 != 0 && c1 != c2, "two outstanding corrs");

    std::optional<std::vector<std::uint8_t>> r1;
    std::optional<std::vector<std::uint8_t>> r2;
    for (int i = 0; i < 300 && (!r1 || !r2); ++i) {
        pair.pump_once(9000 + static_cast<std::uint64_t>(i) * 5);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (!r1) r1 = client.poll(c1);
        if (!r2) r2 = client.poll(c2);
    }
    TEST_ASSERT(r1.has_value() && r2.has_value(), "both resolved");
    TEST_ASSERT(to_string(*r1) == "#one" && to_string(*r2) == "#two", "no cross-correlation");
    return true;
}

bool test_rpc_wait_then_late() {
    LinkPair pair;
    TEST_ASSERT(pair.bring_up(), "pair up");

    // No admission face attached: the request is rejected with kNoHandler and the response never arrives -> wait times out and removes the table entry.
    RpcClient client(pair.a);
    const std::uint64_t corr = client.call_async(to_bytes("nobody-home"));
    TEST_ASSERT(corr != 0, "call accepted while up");
    TEST_ASSERT(client.wait(corr, std::chrono::milliseconds(80)) == std::nullopt,
                "wait times out");
    TEST_ASSERT(client.poll(corr) == std::nullopt, "entry removed after timeout");

    // A reply frame arriving afterwards (no waiter): dropped as late + the count exposed.
    std::vector<wire::FieldValue> fields(2);
    fields[0].integer = static_cast<std::int64_t>(corr);
    fields[1].bytes = to_bytes("too-late");
    std::vector<std::uint8_t> payload;
    TEST_ASSERT(wire::encode_payload(id_of(apollo::contract::gen::MsgId::rpc_response), fields,
                                     payload),
                "fabricate response");
    TEST_ASSERT(pair.b.send(id_of(apollo::contract::gen::MsgId::rpc_response), payload,
                            link::SendClass::kReliable) == link::SendCode::kAccepted,
                "late frame accepted");
    bool seen = false;
    for (int i = 0; i < 200 && !seen; ++i) {
        pair.pump_once(12000 + static_cast<std::uint64_t>(i) * 5);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        seen = client.stats().late_replies > 0;
    }
    TEST_ASSERT(seen, "late reply counted");
    TEST_ASSERT(client.stats().responses == 0, "no entry ever satisfied");
    return true;
}

bool test_rpc_not_up() {
    LinkPair pair;
    TEST_ASSERT(pair.bring_up(), "pair up");

    // A new link with no transport attached (kIdle): issuing = immediate failure (0 sentinel), nothing occupies the table.
    link::InterServerLink idle(link::LinkConfig{"ghost", 0});
    RpcClient client(idle);
    TEST_ASSERT(client.call_async(to_bytes("nope")) == 0, "idle link fails fast");
    TEST_ASSERT(client.call(to_bytes("nope"), std::chrono::milliseconds(50)) == std::nullopt,
                "call wrapper fails fast");
    return true;
}

bool test_rpc_bad_envelope() {
    LinkPair pair;
    TEST_ASSERT(pair.bring_up(), "pair up");

    RpcServer server;
    server.install(pair.b, [](const std::uint8_t*, std::size_t) {
        return std::vector<std::uint8_t>{'x'};
    });
    RpcClient client(pair.a);

    // Field-level invalid request envelope (2 bytes fed to an int64+bytes layout).
    TEST_ASSERT(pair.a.send(id_of(apollo::contract::gen::MsgId::rpc_request), to_bytes("\x01\x02"),
                            link::SendClass::kReliable) == link::SendCode::kAccepted,
                "garbage frame accepted by link");
    bool seen = false;
    for (int i = 0; i < 200 && !seen; ++i) {
        pair.pump_once(15000 + static_cast<std::uint64_t>(i) * 5);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        seen = server.stats().decode_failures > 0;
    }
    TEST_ASSERT(seen, "decode failure counted");
    TEST_ASSERT(server.stats().requests == 0, "no request served");
    TEST_ASSERT(client.stats().responses == 0, "no response produced");
    return true;
}

#else // _WIN32

// The link TCP base is out of scope on Windows (POSIX only): every case steps
// on TcpListener/Connector, so the test bodies idle (same door as
// test_net_link).
bool test_rpc_roundtrip() {
    std::cout << "SKIP (windows: link tcp base posix only)" << std::endl;
    return true;
}
bool test_rpc_concurrent() {
    std::cout << "SKIP (windows: link tcp base posix only)" << std::endl;
    return true;
}
bool test_rpc_wait_then_late() {
    std::cout << "SKIP (windows: link tcp base posix only)" << std::endl;
    return true;
}
bool test_rpc_not_up() {
    std::cout << "SKIP (windows: link tcp base posix only)" << std::endl;
    return true;
}
bool test_rpc_bad_envelope() {
    std::cout << "SKIP (windows: link tcp base posix only)" << std::endl;
    return true;
}

#endif // !_WIN32

} // namespace

int main() {
    const struct {
        const char* name;
        bool (*fn)();
    } cases[] = {
        {"rpc_roundtrip", test_rpc_roundtrip},
        {"rpc_concurrent", test_rpc_concurrent},
        {"rpc_wait_then_late", test_rpc_wait_then_late},
        {"rpc_not_up", test_rpc_not_up},
        {"rpc_bad_envelope", test_rpc_bad_envelope},
    };
    int failed = 0;
    for (const auto& c : cases) {
        if (!c.fn()) {
            std::cerr << "CASE FAILED: " << c.name << std::endl;
            ++failed;
        }
    }
    if (failed == 0) {
        std::cout << "LinkRpcTests: all " << (sizeof(cases) / sizeof(cases[0]))
                  << " cases passed" << std::endl;
        return 0;
    }
    std::cout << "LinkRpcTests: " << failed << " case(s) failed" << std::endl;
    return 1;
}
