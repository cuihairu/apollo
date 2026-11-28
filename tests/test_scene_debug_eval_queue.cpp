// Scene §7.1 admin attach execution-queue tests (scripting-lua §7.1 host wiring).
//
// Coverage:
//   - enqueue does not execute; the first tick runs at the fixed debug point; results are correlated by id
//   - execution failures yield ok=false (error isolation, empty result, fault still counted)
//   - queue depth cap: over-cap submissions are rejected (overflow protection)
//   - results drop the oldest at the depth cap (bounded FIFO, no unbounded backlog)
//   - enqueue without a script attach is rejected; detach clears the queue and stops execution
//   - concurrent cross-thread enqueue loses nothing (Scene's only cross-thread surface)
//   - per-tick rate limiting passes through (over-budget items are marked failed)
//
// Division of responsibilities: this batch = owning scene-thread task queue + fixed debug point at the
// tick boundary + result delivery. transport (admin single entry + control channel forwarding to the
// target process) is left to the admin/control batch.

#include <algorithm>
#include <cstdint>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "apollo/game/world/scene.hpp"
#include "apollo/script/script_runtime.hpp"

using apollo::game::world::Scene;
using apollo::script::ScriptRuntime;

class SceneDebugQueueTest : public ::testing::Test {
protected:
    Scene scene{3u, "dbg"};
    ScriptRuntime rt;

    void attach() {
        ASSERT_TRUE(rt.call_string(
            "boot", "counter = 0\nfunction inc() counter = counter + 1 end\n"));
        scene.attach_script(rt);
    }

    // Counts successful results and ok flags (assertion helper).
    static int ok_count(const std::vector<Scene::DebugEvalResult>& out) {
        int n = 0;
        for (const auto& r : out) {
            if (r.ok) {
                ++n;
            }
        }
        return n;
    }
};

// ── tick-boundary execution + id-correlated delivery ──────────────────────

TEST_F(SceneDebugQueueTest, ExecutesAtTickBoundaryReturnsByRequestId) {
    attach();

    ASSERT_TRUE(scene.enqueue_debug_eval(1, "counter = 41"));
    // No tick yet: not executed (the sandbox does not run ahead of the tick boundary).
    EXPECT_TRUE(scene.drain_debug_eval_results().empty());

    scene.tick(0.016);
    const auto out = scene.drain_debug_eval_results();
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].id, 1u);
    EXPECT_TRUE(out[0].ok);
    EXPECT_TRUE(out[0].result.empty());  // statement path has no return value

    // Side effect is observable: evaluate an expression on the next tick to read it back.
    ASSERT_TRUE(scene.enqueue_debug_eval(2, "counter"));
    scene.tick(0.016);
    const auto out2 = scene.drain_debug_eval_results();
    ASSERT_EQ(out2.size(), 1u);
    EXPECT_EQ(out2[0].id, 2u);
    EXPECT_EQ(out2[0].result, "41");
}

// ── error isolation ────────────────────────────────────────────────────────

// Failure surface: ok=false with result = raw error text (§7.1 contract — the error
// is carried out naturally in the result parameter; host/945 routes by ok).
TEST_F(SceneDebugQueueTest, RuntimeFailureYieldsOkFalse) {
    attach();

    ASSERT_TRUE(scene.enqueue_debug_eval(7, "error('boom')"));
    scene.tick(0.016);

    const auto out = scene.drain_debug_eval_results();
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].id, 7u);
    EXPECT_FALSE(out[0].ok);
    EXPECT_NE(out[0].result.find("boom"), std::string::npos);  // raw error text is in result
    EXPECT_EQ(rt.stats().debug_evals, 1u);  // failures count as executions too
    EXPECT_EQ(rt.stats().fault_runtime, 1u);

    // State remains usable: the next tick can still execute.
    ASSERT_TRUE(scene.enqueue_debug_eval(8, "counter"));
    scene.tick(0.016);
    const auto out2 = scene.drain_debug_eval_results();
    ASSERT_EQ(out2.size(), 1u);
    EXPECT_TRUE(out2[0].ok);
    EXPECT_EQ(out2[0].result, "0");
}

TEST_F(SceneDebugQueueTest, SyntaxErrorYieldsOkFalse) {
    attach();

    ASSERT_TRUE(scene.enqueue_debug_eval(9, "return return"));
    scene.tick(0.016);

    const auto out = scene.drain_debug_eval_results();
    ASSERT_EQ(out.size(), 1u);
    EXPECT_FALSE(out[0].ok);
    EXPECT_FALSE(out[0].result.empty());  // raw syntax error text is in result
    EXPECT_EQ(rt.stats().fault_syntax, 1u);
}

// ── queue boundaries ───────────────────────────────────────────────────────

TEST_F(SceneDebugQueueTest, DepthLimitRejectsOversubscription) {
    attach();
    scene.set_debug_eval_queue_depth(2);

    ASSERT_TRUE(scene.enqueue_debug_eval(1, "1"));
    ASSERT_TRUE(scene.enqueue_debug_eval(2, "2"));
    EXPECT_FALSE(scene.enqueue_debug_eval(3, "3"));  // over the cap: rejected (overflow protection)

    scene.tick(0.016);
    const auto out = scene.drain_debug_eval_results();
    ASSERT_EQ(out.size(), 2u);
    EXPECT_TRUE(out[0].ok);
    EXPECT_TRUE(out[1].ok);
}

TEST_F(SceneDebugQueueTest, ResultsDropOldestWhenNotDrained) {
    attach();
    scene.set_debug_eval_queue_depth(2);

    ASSERT_TRUE(scene.enqueue_debug_eval(1, "1"));
    ASSERT_TRUE(scene.enqueue_debug_eval(2, "2"));
    scene.tick(0.016);  // 2 results, still under the cap

    ASSERT_TRUE(scene.enqueue_debug_eval(3, "3"));
    ASSERT_TRUE(scene.enqueue_debug_eval(4, "4"));
    scene.tick(0.016);  // 4 results → cap 2 → keep the two newest

    const auto out = scene.drain_debug_eval_results();
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0].id, 3u);
    EXPECT_EQ(out[1].id, 4u);
}

// ── attach lifecycle ───────────────────────────────────────────────────────

TEST_F(SceneDebugQueueTest, RejectsEnqueueWithoutRuntime) {
    EXPECT_FALSE(scene.enqueue_debug_eval(1, "1"));  // no attach_script call

    scene.tick(0.016);  // a tick without a script is harmless
    EXPECT_TRUE(scene.drain_debug_eval_results().empty());
}

TEST_F(SceneDebugQueueTest, DetachClearsPendingAndStopsExecution) {
    attach();
    ASSERT_TRUE(scene.enqueue_debug_eval(1, "1"));

    scene.detach_script();
    EXPECT_FALSE(scene.script_attached());

    scene.tick(0.016);  // queued requests are dropped on detach, not executed
    EXPECT_TRUE(scene.drain_debug_eval_results().empty());
    EXPECT_FALSE(scene.enqueue_debug_eval(2, "2"));  // rejected after detach
}

// ── cross-thread surface (mutex-protected, any thread may submit) ─────────

TEST_F(SceneDebugQueueTest, ConcurrentEnqueueNoLoss) {
    attach();
    scene.set_debug_eval_queue_depth(16);

    constexpr int kThreads = 2;
    constexpr int kPer = 4;
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    std::vector<int> accepted(kThreads * kPer, 0);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t] {
            for (int i = 0; i < kPer; ++i) {
                accepted[t * kPer + i] =
                    scene.enqueue_debug_eval(t * 100 + static_cast<std::uint64_t>(i), "x")
                        ? 1
                        : 0;
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }

    int total = 0;
    for (int a : accepted) {
        total += a;
    }
    EXPECT_EQ(total, kThreads * kPer);

    scene.tick(0.016);
    const auto out = scene.drain_debug_eval_results();
    ASSERT_EQ(out.size(), static_cast<std::size_t>(kThreads * kPer));
    std::set<std::uint64_t> ids;
    for (const auto& r : out) {
        EXPECT_TRUE(r.ok);
        EXPECT_TRUE(ids.insert(r.id).second);  // no duplicates, no losses
    }
}

// ── per-tick rate limiting passes through ─────────────────────────────────

TEST_F(SceneDebugQueueTest, RateLimitCapsExecutionsPerTick) {
    attach();  // default debug_eval_max_per_tick = 8
    scene.set_debug_eval_queue_depth(16);

    for (int i = 0; i < 12; ++i) {
        ASSERT_TRUE(scene.enqueue_debug_eval(static_cast<std::uint64_t>(i), "x"));
    }
    scene.tick(0.016);

    const auto out = scene.drain_debug_eval_results();
    ASSERT_EQ(out.size(), 12u);  // the queue runs in one pass; over-budget items are marked failed
    EXPECT_EQ(ok_count(out), 8);  // rate limit in effect (8/tick)
    EXPECT_EQ(rt.stats().debug_evals, 8u);  // rate-limited calls do not count as executions
    EXPECT_EQ(rt.stats().fault_runtime, 4u);
}
