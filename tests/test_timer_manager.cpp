// TimerManager cross-thread / callback-window regression (audit P0#2 fix, 2026-11-12).
// The original implementation held no lock across update()→processSlot, and
// executeTimer called mutex_.unlock() directly (unlocking a lock it did not hold = UB);
// a TimerDesc& reference in the callback window could also be erased by the callback's
// own killTimer → dangling UAF. Fix: copy out the callback arguments, fire outside the
// lock, and re-look-up by id after the callback to advance repeat (dropping the
// unlock/lock trick); wheel/timers_ critical sections now take separate locks.
// Compiled directly into timer_manager.cpp (self-contained, no dependency on the legacy apollo lib).
#include "apollo/core/timer/timer_manager.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iostream>
#include <thread>

namespace {

using apollo::core::timer::TimerManager;

// Pump update() until done() is true or the timeout is hit (timer interval 1ms, resolution 1ms)
bool pump(TimerManager& mgr, const std::function<bool()>& done, int timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        mgr.update();
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return done();
}

// One-shot timer fires once and removes itself
bool test_one_shot_fires_and_removed() {
    TimerManager mgr;
    std::atomic<int> fired{0};
    const auto id = mgr.setTimer(1, [&](apollo::core::timer::TimerId, void*) {
        fired++;
    }, 0, nullptr);  // repeat=0 → one-shot
    if (id == apollo::core::timer::INVALID_TIMER_ID) {
        return false;
    }
    if (!pump(mgr, [&] { return fired.load() > 0; }, 3000)) {
        return false;
    }
    return fired.load() == 1 && mgr.getTimerCount() == 0;
}

// Periodic timer calling killTimer(selfId) inside its callback: the old code left a
// dangling UAF after the erase in the callback window; with the fix the kill takes
// effect and the timer is not reinserted (callback stops itself)
bool test_periodic_callback_self_kill() {
    struct Ctx {
        TimerManager* mgr = nullptr;
        std::atomic<bool> fired{false};
        std::atomic<bool> kill_result{false};
    };
    TimerManager mgr;
    Ctx ctx;
    ctx.mgr = &mgr;
    const auto id = mgr.setTimer(
        1,
        [](apollo::core::timer::TimerId timerId, void* user_data) {
            auto* c = static_cast<Ctx*>(user_data);
            c->fired = true;
            c->kill_result = c->mgr->killTimer(timerId);  // self-stop inside callback
        },
        2, &ctx);  // repeat=2 (periodic)
    if (id == apollo::core::timer::INVALID_TIMER_ID) {
        return false;
    }
    if (!pump(mgr, [&] { return ctx.fired.load(); }, 3000)) {
        return false;
    }
    // killTimer inside the callback should hit (the entry is still registered in the
    // callback window); after the callback, re-lookup by id finds it deleted → no
    // reinsertion, the registry is drained
    return ctx.kill_result.load() && mgr.getTimerCount() == 0;
}

// Concurrent setTimer/killTimer with update(): before the fix, wheel/timers_ had an
// unlocked race. The active set must be bounded (ring kill): with a 1ms interval all
// timers land in the same wheel0 slot0 bucket, and unbounded growth makes a single
// update() call get stuck draining the whole bucket (root cause of the CI ubuntu Debug
// 600s timeout on 2026-11-28 — on slow runners the mutator created timers faster than
// the main thread drained them, so update() never reached its wall-clock checkpoint
// and join was never called); bounding the set leaves race coverage unchanged.
bool test_concurrent_set_kill_during_update() {
    TimerManager mgr;
    std::atomic<bool> stop{false};
    std::thread mutator([&]() {
        std::uint64_t n = 0;
        apollo::core::timer::TimerId ring[64] = {};
        while (!stop.load()) {
            auto id = mgr.setTimer(1, [](apollo::core::timer::TimerId, void*) {},
                                   0xFFFFFFFF, nullptr);
            if (id != apollo::core::timer::INVALID_TIMER_ID) {
                const auto slot = n % 64;
                if (ring[slot] != apollo::core::timer::INVALID_TIMER_ID) {
                    mgr.killTimer(ring[slot]);  // recycle the previous round in this slot (active set ≈64)
                }
                ring[slot] = id;
            }
            ++n;
        }
        for (const auto id : ring) {
            if (id != apollo::core::timer::INVALID_TIMER_ID) {
                mgr.killTimer(id);
            }
        }
    });
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(1);
    while (std::chrono::steady_clock::now() < deadline) {
        mgr.update();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    stop = true;
    mutator.join();
    return true;  // no crash means pass (race regression signal)
}

// High-uptime regression (root cause of the CI TimerManagerTests hang on 2026-11-28):
// tickCount_ used to be uint32, so the first tick truncated via
// static_cast<uint32_t>(nowTicks); once uptime ≥ 2^32 ms (49.71 days), processTick's
// currentTime_ = tickCount_ collapsed into the uint32 wrap domain and update()'s
// while (currentTime_ < nowTicks) never terminated. Promoting tickCount_ to uint64
// removed the first-tick truncation; this case simulates 60 days of uptime via a clock
// seam, and a 1ms one-shot timer must still fire normally.
bool test_high_uptime_first_update_no_hang() {
    struct OffsetGuard {
        ~OffsetGuard() { TimerManager::set_clock_offset_for_test(0); }
    } guard;
    TimerManager::set_clock_offset_for_test(60LL * 24 * 3600 * 1000);  // 60 days
    TimerManager mgr;
    std::atomic<int> fired{0};
    const auto id = mgr.setTimer(1, [&](apollo::core::timer::TimerId, void*) {
        fired++;
    }, 0, nullptr);
    if (id == apollo::core::timer::INVALID_TIMER_ID) {
        return false;
    }
    if (!pump(mgr, [&] { return fired.load() > 0; }, 3000)) {
        return false;
    }
    return fired.load() == 1 && mgr.getTimerCount() == 0;
}

} // namespace

int main() {
    struct Named {
        const char* name;
        bool (*fn)();
    };
    const Named tests[] = {
        {"one_shot_fires_and_removed", test_one_shot_fires_and_removed},
        {"periodic_callback_self_kill", test_periodic_callback_self_kill},
        {"concurrent_set_kill_during_update", test_concurrent_set_kill_during_update},
        {"high_uptime_first_update_no_hang", test_high_uptime_first_update_no_hang},
    };

    for (const auto& t : tests) {
        std::cout << "Running test_" << t.name << "... " << std::flush;
        if (t.fn()) {
            std::cout << "PASSED" << std::endl;
        } else {
            std::cout << "FAILED" << std::endl;
            std::cerr << "apollo_timer_manager_tests failed" << std::endl;
            return 1;
        }
    }

    std::cout << "apollo_timer_manager_tests passed" << std::endl;
    return 0;
}
