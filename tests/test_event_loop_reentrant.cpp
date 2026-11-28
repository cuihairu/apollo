// CR-06 regression: event_loop invoked callbacks while holding a lock, so a callback could reenter this component (addTimer/
// registerHeartbeat/removeReconnect) and deadlock on itself. After the fix, callbacks fire after the lock is released;
// the cases below deadlock with the old implementation (this test has a timeout guard; a timeout fails the test).
#include "apollo/net/event_loop.h"
#include <iostream>
#include <atomic>
#include <chrono>
#include <thread>

#ifdef _WIN32
    #include <winsock2.h>
    #include <windows.h>
#else
    #include <unistd.h>
#endif

namespace {

// Windows has no ::pipe/::close, so use Win32 socketpair semantics to create a pair of readable fds (wakeup/
// the heartbeat observation surface only needs a readable handle); returns true = created, failure = test assertion failure.
bool make_read_pair(socket_t& readEnd, socket_t& writeEnd) {
#ifdef _WIN32
    SOCKET a = INVALID_SOCKET, b = INVALID_SOCKET;
    SOCKADDR_IN addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    int len = static_cast<int>(sizeof addr);
    a = ::socket(AF_INET, SOCK_STREAM, 0);
    if (a == INVALID_SOCKET) return false;
    if (::bind(a, reinterpret_cast<SOCKADDR*>(&addr), sizeof addr) != 0) { ::closesocket(a); return false; }
    if (::getsockname(a, reinterpret_cast<SOCKADDR*>(&addr), &len) != 0) { ::closesocket(a); return false; }
    if (::listen(a, 1) != 0) { ::closesocket(a); return false; }
    b = ::socket(AF_INET, SOCK_STREAM, 0);
    if (b == INVALID_SOCKET) { ::closesocket(a); return false; }
    if (::connect(b, reinterpret_cast<SOCKADDR*>(&addr), sizeof addr) != 0) { ::closesocket(a); ::closesocket(b); return false; }
    SOCKET c = ::accept(a, nullptr, nullptr);
    ::closesocket(a);
    if (c == INVALID_SOCKET) { ::closesocket(b); return false; }
    readEnd = static_cast<socket_t>(c);
    writeEnd = static_cast<socket_t>(b);
    return true;
#else
    int fd[2] = {-1, -1};
    if (::pipe(fd) != 0) return false;
    readEnd = static_cast<socket_t>(fd[0]);
    writeEnd = static_cast<socket_t>(fd[1]);
    return true;
#endif
}

#define TEST_ASSERT(cond, msg) \
    do { if (!(cond)) { std::cerr << "FAIL: " << msg << " (" << __FILE__ << ":" << __LINE__ << ")" << std::endl; return false; } } while (0)

bool test_timer_callback_reentrant() {
    apollo::net::EventLoop loop;
    TEST_ASSERT(loop.init(), "loop init");
    TEST_ASSERT(loop.runInThread(), "loop run in thread");

    std::atomic<int> fires{0};
    // Reenter addTimer/removeTimer from a one-shot timer callback (the old implementation called
    // fire() while holding timerMutex_; reentering addTimer deadlocked on itself).
    const auto self = loop.addTimer(10, [&]() {
        (void)loop.addTimer(10, [&]() { fires.fetch_add(1); });
        fires.fetch_add(1);
    });
    (void)self;

    // HeartbeatManager's internal check timer is fixed at 1000ms and two heartbeats take about 2s; relax to 3s
    // to avoid racing the 2s guard (with the old implementation the deadlock still times out inside the guard).
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (fires.load() < 2 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    loop.stop();
    TEST_ASSERT(fires.load() >= 2, "timer callback reentrant fired (would deadlock before fix)");
    return true;
}

bool test_heartbeat_callback_reentrant() {
    apollo::net::EventLoop loop;
    TEST_ASSERT(loop.init(), "loop init");
    TEST_ASSERT(loop.runInThread(), "loop run in thread");

    apollo::net::HeartbeatManager hb(&loop);
    std::atomic<int> beats{0};
    socket_t readEnd = static_cast<socket_t>(-1);
    socket_t writeEnd = static_cast<socket_t>(-1);
    TEST_ASSERT(make_read_pair(readEnd, writeEnd), "read pair");
    // Reenter updateHeartbeat/addHeartbeat from a callback (the old implementation invoked the callback while holding mutex_,
    // so reentering addHeartbeat deadlocked on itself).
    hb.addHeartbeat(readEnd, 500, [&](socket_t) {
        beats.fetch_add(1);
        hb.updateHeartbeat(readEnd);
        hb.addHeartbeat(readEnd, 500, [](socket_t) {},
                         [](socket_t) {});
    }, [](socket_t) {});

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (beats.load() < 1 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    loop.stop();
    TEST_ASSERT(beats.load() >= 1, "heartbeat callback reentrant fired (would deadlock before fix)");
#ifdef _WIN32
    ::closesocket(readEnd);
    ::closesocket(writeEnd);
#else
    ::close(readEnd);
    ::close(writeEnd);
#endif
    return true;
}

bool test_reconnect_callback_reentrant() {
    apollo::net::EventLoop loop;
    TEST_ASSERT(loop.init(), "loop init");
    TEST_ASSERT(loop.runInThread(), "loop run in thread");

    apollo::net::ReconnectManager rc(&loop);
    std::atomic<int> attempts{0};
    // Reenter removeReconnect from a callback (the old implementation invoked the callback while holding mutex_; reentry
    // into removeReconnect deadlocked on itself).
    static uint64_t reid = 0;
    reid = rc.addReconnect("127.0.0.1", 1, 10, 3, [&]() {
        attempts.fetch_add(1);
        rc.removeReconnect(reid);
        return false;
    });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (attempts.load() < 1 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    loop.stop();
    TEST_ASSERT(attempts.load() >= 1, "reconnect callback reentrant fired (would deadlock before fix)");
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
    run("test_timer_callback_reentrant", test_timer_callback_reentrant);
    run("test_heartbeat_callback_reentrant", test_heartbeat_callback_reentrant);
    run("test_reconnect_callback_reentrant", test_reconnect_callback_reentrant);
    std::cout << "=== Results: " << passed << "/" << total << " passed ===" << std::endl;
    return (passed == total) ? 0 : 1;
}
