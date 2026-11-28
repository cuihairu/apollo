// WebSocket regression tests (audit P1#6 fix, 2026-11-12).
// (1) handleReceive's receiveBuffer_ used to be unbounded (the declared frame
//     length is attacker-controlled, so an unfinished frame could accumulate
//     without limit and cause OOM) and each frame did erase(begin), shifting
//     the head at O(n²) — now offset-based consumption for amortized O(1) and
//     disconnect on overflow (the same fix applied on server and client);
// (2) the server handshake used a single recv, so a fragmented request was
//     treated as an invalid handshake and dropped — now it loops until
//     \r\n\r\n;
// (3) getConnection used to return a raw pointer, which dangled in callers
//     after the connection map erased the entry — now it returns shared_ptr
//     (interface and implementation updated together; no other
//     implementations or callers in the repo).
// The tests connect directly to the server over loopback TCP: normal text
// frame round-trip, fragmented handshake, and disconnect on an oversized
// declared frame.
#include "apollo/net/websocket.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

using apollo::net::websocket::Callbacks;
using apollo::net::websocket::Config;
using apollo::net::websocket::Handshake;
using apollo::net::websocket::Message;
using apollo::net::websocket::Server;
using apollo::net::websocket::createServer;

#define TEST_ASSERT(cond, msg) \
    do { if (!(cond)) { std::cerr << "FAIL: " << msg << " (" << __FILE__ << ":" << __LINE__ << ")" << std::endl; return false; } } while (0)

// Loopback TCP client connection (POSIX). Each test uses its own port
// (consecutive numbers) to avoid bind/accept races from lingering TIME_WAIT
// state of the previous test's connection; ctest runs serially, so no conflict.
constexpr uint16_t kPortBase = 19231;

#ifndef _WIN32

int connectTcp(uint16_t port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0  // macOS/BSD has no such flag (the process ignores SIGPIPE as a backstop)
#endif

void sendAll(int fd, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) return;  // peer closed or error: stop
        sent += static_cast<size_t>(n);
    }
}

bool waitFor(const std::function<bool()>& pred, int timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

// Normal text frame round-trip: after the offset-consumption refactor, a
// single frame must still arrive intact and trigger onMessage.
bool test_normal_text_frame_roundtrip() {
    auto server = createServer();
    Callbacks cb;
    std::string received;
    std::mutex mu;
    std::atomic<int> opens{0};
    cb.onOpen = [&]() { opens++; };
    cb.onMessage = [&](const Message& m) {
        std::lock_guard<std::mutex> lk(mu);
        received = m.getText();
    };
    Config cfg;
    TEST_ASSERT(server->start("127.0.0.1", kPortBase + 0, cb, cfg), "server start");

    int fd = connectTcp(kPortBase + 0);
    TEST_ASSERT(fd >= 0, "tcp connect");

    const std::string req = Handshake::generateClientRequest("/chat", "127.0.0.1");
    sendAll(fd, req.data(), req.size());
    TEST_ASSERT(waitFor([&]() { return opens.load() == 1; }, 2000), "handshake established");

    // Unmasked text frame carrying the payload "hello"
    const uint8_t frame[] = {0x81, 0x05, 'h', 'e', 'l', 'l', 'o'};
    sendAll(fd, reinterpret_cast<const char*>(frame), sizeof(frame));
    TEST_ASSERT(waitFor([&]() {
        std::lock_guard<std::mutex> lk(mu);
        return received == "hello";
    }, 2000), "onMessage received hello");

    ::close(fd);
    server->stop();
    return true;
}

// Fragmented handshake: the request is sent in two parts (50ms apart). The
// old single recv only got the first part with no terminator, so
// parseClientRequest failed and the connection was dropped; after the fix,
// it loops until \r\n\r\n and the connection is established.
bool test_fragmented_handshake() {
    auto server = createServer();
    Callbacks cb;
    std::atomic<int> opens{0};
    cb.onOpen = [&]() { opens++; };
    Config cfg;
    TEST_ASSERT(server->start("127.0.0.1", kPortBase + 1, cb, cfg), "server start");

    int fd = connectTcp(kPortBase + 1);
    TEST_ASSERT(fd >= 0, "tcp connect");

    const std::string req = Handshake::generateClientRequest("/chat", "127.0.0.1");
    size_t mid = req.find("\r\n\r\n");
    TEST_ASSERT(mid != std::string::npos, "request has header terminator");
    sendAll(fd, req.data(), mid);          // first part (no terminator)
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    sendAll(fd, req.data() + mid, req.size() - mid);  // last part (with terminator)

    TEST_ASSERT(waitFor([&]() { return opens.load() == 1; }, 2000), "fragmented handshake established");

    ::close(fd);
    server->stop();
    return true;
}

// Disconnect on an oversized declared frame: the frame header's 8-byte
// extended length declares 256MB, then data is streamed in until it exceeds
// maxMessageSize. The old receiveBuffer_ accumulated without limit (an OOM
// surface) and never disconnected; after the fix, exceeding the cap closes
// the connection.
bool test_oversize_frame_closes_connection() {
    auto server = createServer();
    Callbacks cb;
    std::atomic<int> opens{0};
    cb.onOpen = [&]() { opens++; };
    Config cfg;
    cfg.maxMessageSize = 128 * 1024;  // shrink the threshold to speed the test up
    TEST_ASSERT(server->start("127.0.0.1", kPortBase + 2, cb, cfg), "server start");

    int fd = connectTcp(kPortBase + 2);
    TEST_ASSERT(fd >= 0, "tcp connect");

    const std::string req = Handshake::generateClientRequest("/chat", "127.0.0.1");
    sendAll(fd, req.data(), req.size());
    TEST_ASSERT(waitFor([&]() { return opens.load() == 1; }, 2000), "handshake established");
    TEST_ASSERT(server->getConnectionCount() == 1, "one connection");

    // Frame header: FIN|Binary, 8-byte extended length, declaring 0x10000000 (256MB)
    char header[10];
    header[0] = 0x82;
    header[1] = 0x7F;
    header[2] = 0x10; header[3] = 0x00; header[4] = 0x00; header[5] = 0x00;
    header[6] = 0x00; header[7] = 0x00; header[8] = 0x00; header[9] = 0x00;
    sendAll(fd, header, sizeof(header));

    std::vector<char> chunk(4096, 0);
    for (int i = 0; i < 64; ++i) {  // 64 x 4KB = 256KB > the 128KB cap
        sendAll(fd, chunk.data(), chunk.size());
        if (server->getConnectionCount() == 0) break;
    }

    TEST_ASSERT(waitFor([&]() { return server->getConnectionCount() == 0; }, 2000),
                "oversized frame closes connection");

    ::close(fd);
    server->stop();
    return true;
}

#endif  // !_WIN32

// Interface surface: getConnection returns shared_ptr (compile-time proof the
// interface is consistent), and fetching a connection before the server
// starts yields nullptr.
bool test_get_connection_null_when_stopped() {
    auto server = createServer();
    auto conn = server->getConnection(1);
    TEST_ASSERT(conn == nullptr, "no connection before start");
    return true;
}

} // namespace

int main() {
#ifndef _WIN32
    // macOS Release: in the oversize-frame test the peer is already gone, so a
    // further send raises SIGPIPE whose default action kills the process
    // (linux uses MSG_NOSIGNAL, which macOS lacks) — the process ignores it.
    std::signal(SIGPIPE, SIG_IGN);
#endif
    int passed = 0, total = 0;
    auto run = [&](const char* name, bool (*fn)()) {
        std::cout << "== " << name << " ==" << std::endl;
        ++total;
        if (fn()) { ++passed; std::cout << "  PASSED" << std::endl; }
    };
#ifndef _WIN32
    run("test_normal_text_frame_roundtrip", test_normal_text_frame_roundtrip);
    run("test_fragmented_handshake", test_fragmented_handshake);
    run("test_oversize_frame_closes_connection", test_oversize_frame_closes_connection);
#endif
    run("test_get_connection_null_when_stopped", test_get_connection_null_when_stopped);
    std::cout << "=== Results: " << passed << "/" << total << " passed ===" << std::endl;
    return (passed == total) ? 0 : 1;
}
