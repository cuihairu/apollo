// SessionManager regressions (audit P1#10 fix, 2026-11-12).
// (1) internalCloseSession/update/shutdown used to trigger listener_
//   callbacks via Session::close / Session::update while holding mutex_;
//   a listener reentering the manager then self-deadlocked (std::mutex is
//   non-recursive). (2) SessionHelper::sendPacket sent the length header and
//   the body in two separate sends; if the second failed, the whole stream
//   was skewed (all subsequent packets parsed wrongly) — now combined into
//   a single send, with a disconnect on failure.
// Note: SessionManager is a singleton and Session snapshots the listener
// pointer at creation — test bodies are wrapped in lambdas, listeners
// outlive the lambdas, and shutdown is uniformly performed on exit, so an
// early assertion return cannot leak a dangling listener to the next test.
#include "apollo/net/session_manager.h"
#include <atomic>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

using apollo::net::IConnection;
using apollo::net::ISession;
using apollo::net::ISessionListener;
using apollo::net::SessionState;

#define TEST_ASSERT(cond, msg) \
    do { if (!(cond)) { std::cerr << "FAIL: " << msg << " (" << __FILE__ << ":" << __LINE__ << ")" << std::endl; return false; } } while (0)

// Fake connection: records the byte count of every send and can be
// configured to fail from the Nth send onward. closedFlag is held via
// shared_ptr so the test can still safely assert the closed state after
// the session (and with it the connection) has been destroyed
class FakeConnection : public IConnection {
public:
    int getFd() const override { return -1; }
    bool isConnected() const override { return !closed_; }
    bool send(const void* /*data*/, size_t length) override {
        sendSizes.push_back(length);
        if (failFromSend_ >= 0 && static_cast<int>(sendSizes.size()) > failFromSend_) {
            return false;
        }
        return true;
    }
    int receive(void* /*buffer*/, size_t /*size*/) override { return 0; }
    void close() override {
        closed_ = true;
        closedFlag->store(true);
    }
    std::string getRemoteAddress() const override { return "127.0.0.1"; }
    uint16_t getRemotePort() const override { return 0; }

    std::vector<size_t> sendSizes;
    int failFromSend_ = -1;  // fail from the Nth send (1-based) onward;
                             // -1 = never fail
    bool closed_ = false;
    std::shared_ptr<std::atomic<bool>> closedFlag = std::make_shared<std::atomic<bool>>(false);
};

// Reentrant listener: calls back into the manager from callbacks (used to
// deadlock before the fix)
class ReentrantListener : public ISessionListener {
public:
    explicit ReentrantListener(apollo::net::SessionManager& mgr) : mgr_(mgr) {}

    void onConnected(uint64_t) override {}
    void onDisconnected(uint64_t sessionId, int reason) override {
        disconnectedCount++;
        lastReason = reason;
        // reenter the manager: before the fix this took the lock again →
        // deadlock
        (void)mgr_.getSession(sessionId);
        (void)mgr_.getSessionCount();
    }
    void onDataReceived(uint64_t, const void*, size_t) override {}
    void onDataSent(uint64_t) override {}
    void onAuthenticated(uint64_t, uint64_t) override {}
    void onTimeout(uint64_t sessionId) override {
        timeoutCount++;
        (void)mgr_.getSession(sessionId);  // reentrant call
    }

    apollo::net::SessionManager& mgr_;
    std::atomic<int> disconnectedCount{0};
    std::atomic<int> timeoutCount{0};
    std::atomic<int> lastReason{0};
};

std::unique_ptr<FakeConnection> makeConn() {
    return std::make_unique<FakeConnection>();
}

// audit P1#10 deadlock face (1): closeSession triggered onDisconnected via
// Session::close on the locked path, so a reentrant listener self-deadlocked.
// After the fix, it is triggered after releasing the lock.
bool test_close_session_reentrant_listener() {
    auto& mgr = apollo::net::SessionManager::instance();
    mgr.setListener(nullptr);
    mgr.shutdown();
    ReentrantListener listener(mgr);
    mgr.initialize(100);
    mgr.setListener(&listener);
    auto closedFlag = std::make_shared<std::atomic<bool>>(false);

    const bool ok = [&]() -> bool {
        auto conn = makeConn();
        conn->closedFlag = closedFlag;
        ISession* session = mgr.createSession(std::move(conn));
        TEST_ASSERT(session != nullptr, "create");
        const uint64_t sid = session->getSessionId();
        TEST_ASSERT(mgr.getSessionCount() == 1, "count 1");

        mgr.closeSession(sid, 7);

        TEST_ASSERT(listener.disconnectedCount.load() == 1, "onDisconnected fired once");
        TEST_ASSERT(listener.lastReason.load() == 7, "reason propagated");
        TEST_ASSERT(mgr.getSession(sid) == nullptr, "session removed");
        TEST_ASSERT(mgr.getSessionCount() == 0, "count 0");
        TEST_ASSERT(closedFlag->load(), "connection closed");
        return true;
    }();

    mgr.setListener(nullptr);
    mgr.shutdown();
    return ok;
}

// Deadlock face (2): kickPlayer / closeSessionByPlayerId share the same
// locked path. The player mapping is maintained by the manager's
// onAuthenticated (Session::setPlayerId only changes the session's own
// state).
bool test_kick_player_reentrant_listener() {
    auto& mgr = apollo::net::SessionManager::instance();
    mgr.setListener(nullptr);
    mgr.shutdown();
    ReentrantListener listener(mgr);
    mgr.initialize(100);
    mgr.setListener(&listener);

    const bool ok = [&]() -> bool {
        ISession* session = mgr.createSession(makeConn());
        TEST_ASSERT(session != nullptr, "create");
        session->setPlayerId(42);
        mgr.onAuthenticated(session->getSessionId(), 42);
        TEST_ASSERT(mgr.getSessionByPlayerId(42) == session, "player map");

        TEST_ASSERT(mgr.kickPlayer(42, 3), "kick");
        TEST_ASSERT(listener.disconnectedCount.load() == 1, "onDisconnected fired once");
        TEST_ASSERT(mgr.getSessionByPlayerId(42) == nullptr, "player map cleared");
        TEST_ASSERT(mgr.getSessionCount() == 0, "count 0");
        return true;
    }();

    mgr.setListener(nullptr);
    mgr.shutdown();
    return ok;
}

// Deadlock face (3): update triggered onTimeout + onDisconnected inside the
// lock via Session::update. After the fix, both are triggered after
// releasing the lock, and already-disconnected sessions are reaped in the
// same pass.
bool test_update_timeout_reentrant_listener() {
    auto& mgr = apollo::net::SessionManager::instance();
    mgr.setListener(nullptr);
    mgr.shutdown();
    ReentrantListener listener(mgr);
    mgr.initialize(100);
    mgr.setListener(&listener);

    const bool ok = [&]() -> bool {
        mgr.setDefaultTimeout(1000);  // setTimeout lives on the Session
                                     // implementation, injected via the
                                     // default value
        ISession* session = mgr.createSession(makeConn());
        TEST_ASSERT(session != nullptr, "create");
        const uint64_t sid = session->getSessionId();
        // lastActiveTime starts at Time::now() (ms, on the order of the
        // process uptime), so timing is relative to that value
        const uint64_t base = session->getInfo().lastActiveTime;

        // not timed out: nothing happens
        mgr.update(base + 500);
        TEST_ASSERT(listener.timeoutCount.load() == 0, "no timeout before deadline");

        // timed out: onTimeout + session close, both outside the lock;
        // already-disconnected sessions are reaped in the same pass (same
        // same-pass removal assertion semantics as the original)
        mgr.update(base + 2000);
        TEST_ASSERT(listener.timeoutCount.load() == 1, "onTimeout fired once");
        TEST_ASSERT(listener.disconnectedCount.load() == 1, "onDisconnected fired once");
        TEST_ASSERT(mgr.getSession(sid) == nullptr, "closed and reaped same pass");
        TEST_ASSERT(mgr.getSessionCount() == 0, "count 0");
        return true;
    }();

    mgr.setListener(nullptr);
    mgr.shutdown();
    return ok;
}

// Deadlock face (4): shutdown closed sessions one by one under the lock
bool test_shutdown_reentrant_listener() {
    auto& mgr = apollo::net::SessionManager::instance();
    mgr.setListener(nullptr);
    mgr.shutdown();
    ReentrantListener listener(mgr);
    mgr.initialize(100);
    mgr.setListener(&listener);

    const bool ok = [&]() -> bool {
        for (int i = 0; i < 3; ++i) {
            TEST_ASSERT(mgr.createSession(makeConn()) != nullptr, "create");
        }
        TEST_ASSERT(mgr.getSessionCount() == 3, "count 3");

        mgr.shutdown();
        TEST_ASSERT(listener.disconnectedCount.load() == 3, "all onDisconnected fired");
        TEST_ASSERT(mgr.getSessionCount() == 0, "count 0");
        return true;
    }();

    mgr.setListener(nullptr);
    mgr.shutdown();
    return ok;
}

// audit P1#10 stream skew: sendPacket must send the complete frame (4-byte
// header + body) in one send; a send failure must disconnect. In the
// original, when the second of two sends failed the stream was already
// skewed while the session stayed alive.
bool test_send_packet_single_send_and_disconnect_on_fail() {
    auto& mgr = apollo::net::SessionManager::instance();
    mgr.setListener(nullptr);
    mgr.shutdown();
    ReentrantListener listener(mgr);
    mgr.initialize(100);
    mgr.setListener(&listener);
    FakeConnection* rawConn = nullptr;

    const bool ok = [&]() -> bool {
        auto conn = makeConn();
        rawConn = conn.get();
        ISession* session = mgr.createSession(std::move(conn));
        TEST_ASSERT(session != nullptr, "create");

        const char payload[] = "hello-frame";
        TEST_ASSERT(apollo::net::SessionHelper::sendPacket(session, payload, sizeof(payload)), "send ok");
        // single send with length = 4 + sizeof(payload) (the original sent
        // 4 and sizeof in two calls)
        TEST_ASSERT(rawConn->sendSizes.size() == 1, "single send per packet");
        TEST_ASSERT(rawConn->sendSizes[0] == 4 + sizeof(payload), "frame is header+body combined");

        // next send fails: disconnect (the stream cannot be resumed)
        rawConn->failFromSend_ = 1;
        TEST_ASSERT(!apollo::net::SessionHelper::sendPacket(session, payload, sizeof(payload)), "send fails");
        TEST_ASSERT(session->getState() == SessionState::Disconnected, "session disconnected on partial stream");
        TEST_ASSERT(listener.disconnectedCount.load() == 1, "disconnect notified once");
        return true;
    }();

    mgr.setListener(nullptr);
    mgr.shutdown();
    return ok;
}

bool test_send_packet_empty_payload() {
    auto& mgr = apollo::net::SessionManager::instance();
    mgr.setListener(nullptr);
    mgr.shutdown();
    mgr.initialize(100);
    FakeConnection* rawConn = nullptr;

    const bool ok = [&]() -> bool {
        auto conn = makeConn();
        rawConn = conn.get();
        ISession* session = mgr.createSession(std::move(conn));

        TEST_ASSERT(apollo::net::SessionHelper::sendPacket(session, nullptr, 0), "empty packet sends header only");
        TEST_ASSERT(rawConn->sendSizes.size() == 1 && rawConn->sendSizes[0] == 4,
                    "empty frame is 4-byte header");
        return true;
    }();

    mgr.setListener(nullptr);
    mgr.shutdown();
    return ok;
}

} // namespace

int main() {
    int passed = 0, total = 0;
    auto run = [&](const char* name, bool (*fn)()) {
        std::cout << "== " << name << " ==" << std::endl;
        ++total;
        if (fn()) { ++passed; std::cout << "  PASSED" << std::endl; }
    };
    run("test_close_session_reentrant_listener", test_close_session_reentrant_listener);
    run("test_kick_player_reentrant_listener", test_kick_player_reentrant_listener);
    run("test_update_timeout_reentrant_listener", test_update_timeout_reentrant_listener);
    run("test_shutdown_reentrant_listener", test_shutdown_reentrant_listener);
    run("test_send_packet_single_send_and_disconnect_on_fail", test_send_packet_single_send_and_disconnect_on_fail);
    run("test_send_packet_empty_payload", test_send_packet_empty_payload);
    std::cout << "=== Results: " << passed << "/" << total << " passed ===" << std::endl;
    return (passed == total) ? 0 : 1;
}
