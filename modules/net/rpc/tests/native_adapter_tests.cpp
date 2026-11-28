// NativeAdapter regressions (audit P1#5 fix, 2026-11-12).
// (1) NativeConnection::handleRecv read the length header as a native-endian
//   *reinterpret_cast<uint32_t*> — misaligned/aliasing UB, and on
//   little-endian machines byte-order-incompatible with the sender
//   (SessionHelper::sendPacket encodes big-endian): valid packets were
//   judged oversized and the connection was dropped, so not a single packet
//   arrived. Fixed by assembling the header byte-by-byte in big-endian
//   order (socketpair cross-check: big-endian frames must be delivered
//   intact).
// (2) NativeNetworkManager::processEvents/stop used to iterate listeners_/
//   connectors_ without the lock, racing against multiple IO threads and
//   locked mutators such as createListener/removeListener — fixed with a
//   locked snapshot and processing after the lock is released (the test
//   registers real listener/connector objects so update() exercises the
//   snapshot path, with an ASan build under load).
#include "apollo/net/adapters/native_adapter.h"

#include <cstring>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

using apollo::net::adapters::NativeConnection;
using apollo::net::adapters::NativeNetworkManager;

#define TEST_ASSERT(cond, msg) \
    do { if (!(cond)) { std::cerr << "FAIL: " << msg << " (" << __FILE__ << ":" << __LINE__ << ")" << std::endl; return false; } } while (0)

// Wrap a frame with the same big-endian 4-byte length header as the sender
static void appendFrame(std::string& wire, const std::string& payload) {
    const uint32_t n = static_cast<uint32_t>(payload.size());
    wire += static_cast<char>((n >> 24) & 0xFF);
    wire += static_cast<char>((n >> 16) & 0xFF);
    wire += static_cast<char>((n >> 8) & 0xFF);
    wire += static_cast<char>(n & 0xFF);
    wire += payload;
}

#ifndef _WIN32
// Big-endian frame cross-check: a raw little-endian read turns the header
// 00 00 00 05 into 0x05000000, judged oversized and disconnected; before
// the fix this test received no packets and the connection was marked closed
bool test_recv_framing_big_endian() {
    int fds[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair");

    auto conn = std::make_shared<NativeConnection>(fds[0], 1, "127.0.0.1", 1);
    std::vector<std::pair<uint32_t, std::string>> got;
    conn->setPacketHandler([&](NativeConnection*, const char* data, uint32_t len) {
        got.emplace_back(len, std::string(data, len));
    });

    std::string wire;
    appendFrame(wire, "hello");
    appendFrame(wire, "abc");
    const ssize_t wireLen = static_cast<ssize_t>(wire.size());
    TEST_ASSERT(::write(fds[1], wire.data(), wire.size()) == wireLen, "write frames");
    ::close(fds[1]);  // close the write end: buffered data stays readable,
                      // later recv returns immediately instead of hanging

    // the peer has closed, so recv must return; bounded retries guard
    // against unexpected fragmentation
    for (int i = 0; i < 10 && got.size() < 2; ++i) {
        (void)conn->handleRecv();
    }
    TEST_ASSERT(got.size() == 2, "two packets delivered");
    TEST_ASSERT(got[0].first == 5 && got[0].second == "hello", "frame 1 intact");
    TEST_ASSERT(got[1].first == 3 && got[1].second == "abc", "frame 2 intact");
    TEST_ASSERT(conn->isConnected() && !conn->shouldClose(), "connection stays open");
    return true;
}

// Oversize guard: a declared length > 64K must disconnect and dispatch nothing
bool test_recv_oversize_rejected() {
    int fds[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair");

    auto conn = std::make_shared<NativeConnection>(fds[0], 2, "127.0.0.1", 1);
    int delivered = 0;
    conn->setPacketHandler([&](NativeConnection*, const char*, uint32_t) { ++delivered; });

    const unsigned char oversized[4] = {0x00, 0x01, 0x00, 0x01};  // 65537 > 64K
    TEST_ASSERT(::write(fds[1], oversized, sizeof(oversized)) == 4, "write header");
    ::close(fds[1]);

    (void)conn->handleRecv();
    TEST_ASSERT(delivered == 0, "no packet dispatched");
    TEST_ASSERT(conn->shouldClose(), "oversize marks for close");
    return true;
}
#endif

// audit M4 same-pattern leftover: LengthPrefixPacketParser (a second length
// header decode on the public API surface) also read native-endian raw — a
// big-endian frame on a little-endian machine read as the byte-swapped value
// (5 → 0x05000000, judged oversized, returns -1). Fixed with byte-by-byte
// big-endian assembly + a subtraction-based guard against wraparound (same
// as handleRecv).
bool test_length_prefix_parser_big_endian() {
    using apollo::net::adapters::LengthPrefixPacketParser;
    LengthPrefixPacketParser parser;

    // big-endian frame "hello" (5): a raw read sees 0x05000000, oversized, -1
    std::string wire;
    appendFrame(wire, "hello");
    const int32_t r1 = parser.parse(wire.data(), static_cast<uint32_t>(wire.size()));
    TEST_ASSERT(r1 == static_cast<int32_t>(wire.size()), "big-endian frame accepted");

    // incomplete frame (header + 1 body byte): needMore form, returns 0
    const int32_t r2 = parser.parse(wire.data(), 6);
    TEST_ASSERT(r2 == 0, "partial frame asks for more");
    // not even a full header: 0
    TEST_ASSERT(parser.parse(wire.data(), 3) == 0, "short header asks for more");

    // oversize (65537 > 64K): returns -1
    const unsigned char oversized[8] = {0x00, 0x01, 0x00, 0x01, 'x', 'x', 'x', 'x'};
    TEST_ASSERT(parser.parse(reinterpret_cast<const char*>(oversized),
                             sizeof(oversized)) == -1,
                "oversize rejected");

    // two frames back to back: the first frame's consumed length is exact
    appendFrame(wire, "abc");
    const int32_t r3 = parser.parse(wire.data(), static_cast<uint32_t>(wire.size()));
    TEST_ASSERT(r3 == static_cast<int32_t>(4 + 5), "first frame length exact");
    return true;
}

// Snapshot path: after registering a listener/connector, update() takes a
// locked snapshot and polls outside the lock, then stop() winds down under
// the lock — before the fix this path trampled the IO threads / mutation
// entry points with no locking
bool test_manager_snapshot_update_stop() {
    NativeNetworkManager mgr;
    apollo::net::NetworkConfig cfg;
    TEST_ASSERT(mgr.initialize(cfg), "initialize");

    TEST_ASSERT(mgr.createListener("l1") != nullptr, "create listener");
    TEST_ASSERT(mgr.createListener("l1") == nullptr, "duplicate name rejected");
    TEST_ASSERT(mgr.createConnector("c1") != nullptr, "create connector");
    TEST_ASSERT(mgr.getListener("l1") != nullptr, "listener registered");
    TEST_ASSERT(mgr.getConnector("c1") != nullptr, "connector registered");

    mgr.update();
    mgr.update();

    TEST_ASSERT(mgr.removeConnector("c1"), "remove connector");
    TEST_ASSERT(mgr.removeConnector("c1") == false, "double remove rejected");
    mgr.removeAllListeners();
    TEST_ASSERT(mgr.getListener("l1") == nullptr, "all listeners removed");

    mgr.stop();
    return true;
}

} // namespace

int main() {
    int passed = 0, total = 0;
    auto run = [&](const char* name, bool (*fn)()) {
        std::cout << "== " << name << " ==" << std::endl;
        ++total;
        if (fn()) { ++passed; std::cout << "  PASSED" << std::endl; }
    };
#ifndef _WIN32
    run("test_recv_framing_big_endian", test_recv_framing_big_endian);
    run("test_recv_oversize_rejected", test_recv_oversize_rejected);
#endif
    run("test_length_prefix_parser_big_endian", test_length_prefix_parser_big_endian);
    run("test_manager_snapshot_update_stop", test_manager_snapshot_update_stop);
    std::cout << "=== Results: " << passed << "/" << total << " passed ===" << std::endl;
    return (passed == total) ? 0 : 1;
}
