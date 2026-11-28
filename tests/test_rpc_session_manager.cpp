#include "apollo/net/session_manager.h"

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <thread>
#include <cstdlib>

namespace {

class NullConnection : public apollo::net::IConnection {
public:
    int getFd() const override { return -1; }
    bool isConnected() const override { return false; }
    bool send(const void*, size_t) override { return false; }
    int receive(void*, size_t) override { return 0; }
    void close() override {}
    std::string getRemoteAddress() const override { return {}; }
    uint16_t getRemotePort() const override { return 0; }
};

class RecordingConnection : public NullConnection {
public:
    bool isConnected() const override { return true; }
    bool send(const void*, size_t) override {
        if (block) {
            // Block inside send to reliably create the broadcast outside-the-lock window.
            enteredSend.store(true);
            while (!release) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        return true;
    }
    bool block = false;
    std::atomic<bool> enteredSend{false};
    std::atomic<bool> release{false};
};

// Reentrant-callback-under-lock regression (CR-09 review): onDisconnected calling
// getSession while holding mutex_ would re-lock a non-recursive mutex and self-deadlock.
// After the fix it looks up sessions_ directly with no second lock. Guarded with a watchdog
// that fails with exit 2 under the original implementation.
bool test_onDisconnected_no_double_lock() {
    auto& manager = apollo::net::SessionManager::instance();
    manager.initialize(1);
    auto session = manager.createSession(std::make_unique<NullConnection>());
    if (session == nullptr) {
        std::cerr << "onDisconnected: createSession failed\n";
        return false;
    }

    std::atomic<bool> returned{false};
    std::thread watcher([&] {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!returned.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (!returned.load()) {
            std::cerr << "onDisconnected self-deadlocked\n";
            std::exit(2);
        }
    });
    manager.onDisconnected(session->getSessionId(), 0);
    returned.store(true);
    watcher.join();

    const bool ok = manager.getSessionCount() == 1;  // mapping not cleared, only player mapping removed
    manager.shutdown();
    return ok;
}

// Concurrent closeSession during a broadcast's outside-the-lock send (CR-09 review):
// sessions_ stores shared_ptr, so after close erases the mapping the broadcast's local
// copy keeps the Session alive — no dangling pointer. Before the fix, a bare unique_ptr was
// destroyed on erase and the outside-the-lock send used a dangling pointer (UB, caught by ASan).
bool test_broadcast_keeps_alive_during_close() {
    auto& manager = apollo::net::SessionManager::instance();
    manager.initialize(1);
    auto session = manager.createSession(std::make_unique<RecordingConnection>());
    if (session == nullptr) {
        std::cerr << "broadcast: createSession failed\n";
        return false;
    }

    auto* blocking = static_cast<RecordingConnection*>(nullptr);
    // createSession takes ownership of the connection; Session::getConnection() returns a raw
    // pointer, used here in the test only for blocking control. createSession returns ISession*,
    // so downcast to reach the observation surface.
    if (auto* s = dynamic_cast<apollo::net::Session*>(session)) {
        blocking = static_cast<RecordingConnection*>(s->getConnection());
    }
    if (blocking == nullptr) {
        manager.shutdown();
        return false;
    }
    blocking->block = true;
    std::thread closer([&] {
        // Wait until broadcast enters its outside-the-lock send (holding a shared_ptr copy)
        // before closing, to reliably reproduce the "concurrent closeSession during send" window.
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!blocking->enteredSend.load() &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (blocking->enteredSend.load()) {
            manager.closeSession(session->getSessionId(), 0);
        }
        blocking->release.store(true);
    });
    // Broadcast copies shared_ptr, leaves the lock, then sends one by one; concurrent close
    // and send are harmless.
    (void)manager.broadcast(nullptr, 0);
    closer.join();

    // After close the mapping is erased (count 0 or 1 is fine — the send/close race outcome is
    // irrelevant); what matters is no crash (a dangling pointer fails under ASan/TSan).
    // Key assertion: concurrent closeSession leaves no dangling pointer (a UAF fails under
    // ASan/TSan); the session has been erased. sendCalls is not read here — after the session
    // is destroyed, blocking would dangle.
    const bool ok = manager.getSessionCount() == 0;
    manager.shutdown();
    return ok;
}

// Finding 1: getInfo().state must reflect the atomic state_ in real time, not stay stuck at
// Connecting forever.
bool test_getInfo_state_reflects_atomic() {
    auto& manager = apollo::net::SessionManager::instance();
    manager.initialize(1);
    auto* session = manager.createSession(std::make_unique<NullConnection>());
    if (session == nullptr) {
        std::cerr << "getInfo_state: createSession failed\n";
        return false;
    }
    // createSession calls markConnected, setting Connected; the getInfo snapshot must match.
    const auto st = session->getInfo().state;
    const bool ok = st == apollo::net::SessionState::Connected;
    if (!ok) {
        std::cerr << "getInfo_state: expected Connected, got "
                  << static_cast<int>(st) << "\n";
    }
    manager.shutdown();
    return ok;
}

// Finding 2: setPlayerId concurrent with close must not revive a closed session
// (atomic CAS transition).
bool test_setPlayerId_no_revive_after_close() {
    auto& manager = apollo::net::SessionManager::instance();
    manager.initialize(1);
    auto* session = manager.createSession(std::make_unique<NullConnection>());
    if (session == nullptr) {
        std::cerr << "setPlayerId: createSession failed\n";
        return false;
    }
    // Close first, then setPlayerId; CAS must fail and the state stays Disconnected,
    // never revived to Authenticated.
    session->close(0);
    const auto before = session->getState();
    session->setPlayerId(99);
    const auto after = session->getState();
    const bool ok = before == apollo::net::SessionState::Disconnected &&
                    after == apollo::net::SessionState::Disconnected;
    if (!ok) {
        std::cerr << "setPlayerId: revived closed session (before="
                  << static_cast<int>(before) << " after="
                  << static_cast<int>(after) << ")\n";
    }
    manager.shutdown();
    return ok;
}

// Finding 2 — concurrency window: with setPlayerId and close genuinely concurrent (not
// serialized), the final state must remain Disconnected. The old implementation's non-atomic
// load-then-store let a concurrent close set Disconnected between the two steps, only for the
// store to write back Authenticated — the revival always shows up in the final state (close
// is the last writer: if the CAS wins first, close overwrites it; if the CAS arrives later,
// it fails).
// Pass/fail is not judged by "whether the callback fires after close returns": a successful
// CAS first is a legal interleaving whose callback may be scheduled after close, so judging
// by callback timing would randomly false-alarm on a correct implementation (audit finding
// corrected).
bool test_setPlayerId_concurrent_close_no_revive() {
    auto& manager = apollo::net::SessionManager::instance();
    manager.initialize(1);

    constexpr int kRounds = 200;
    int failures = 0;
    for (int i = 0; i < kRounds; ++i) {
        auto* session = manager.createSession(std::make_unique<NullConnection>());
        if (session == nullptr) {
            std::cerr << "setPlayerId_concurrent: createSession failed\n";
            manager.shutdown();
            return false;
        }

        std::atomic<bool> go{false};
        std::thread closer([&] {
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            session->close(0);
        });
        std::thread setter([&] {
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            session->setPlayerId(99);
        });
        go.store(true, std::memory_order_release);
        closer.join();
        setter.join();

        // Revival criterion = final state: regardless of whether close or setPlayerId goes
        // first, close is the last writer, so the session must end at Disconnected; ending at
        // Authenticated means the old implementation's two-step write revived a closed session.
        if (session->getState() != apollo::net::SessionState::Disconnected) {
            ++failures;
        }
        manager.closeSession(session->getSessionId(), 0);
    }

    manager.shutdown();
    return failures == 0;
}

} // namespace

int main() {
    int passed = 0, total = 0;
    auto run = [&](const char* name, bool (*fn)()) {
        std::cout << "== " << name << " ==" << std::endl;
        ++total;
        if (fn()) { ++passed; std::cout << "  PASSED" << std::endl; }
    };
    run("getSessionByPlayerId_no_double_lock", []() {
        auto& manager = apollo::net::SessionManager::instance();
        manager.initialize(1);
        auto* session = manager.createSession(std::make_unique<RecordingConnection>());
        if (session == nullptr) { return false; }
        session->setPlayerId(77);
        manager.onAuthenticated(session->getSessionId(), 77);

        std::atomic<bool> returned{false};
        std::thread watcher([&] {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!returned.load() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (!returned.load()) {
                std::cerr << "getSessionByPlayerId self-deadlocked\n";
                std::exit(2);
            }
        });
        auto* found = manager.getSessionByPlayerId(77);
        returned.store(true);
        watcher.join();

        bool ok = found == session;
        if (ok) {
            const auto broadcastCount = manager.broadcast(nullptr, 0);
            ok = broadcastCount == 1;
        }
        manager.shutdown();
        return ok;
    });
    run("onDisconnected_no_double_lock", test_onDisconnected_no_double_lock);
    run("broadcast_keeps_alive_during_close", test_broadcast_keeps_alive_during_close);
    run("getInfo_state_reflects_atomic", test_getInfo_state_reflects_atomic);
    run("setPlayerId_no_revive_after_close", test_setPlayerId_no_revive_after_close);
    run("setPlayerId_concurrent_close_no_revive", test_setPlayerId_concurrent_close_no_revive);
    std::cout << "=== Results: " << passed << "/" << total << " passed ===" << std::endl;
    return (passed == total) ? 0 : 1;
}
