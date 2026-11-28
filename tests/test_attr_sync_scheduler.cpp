// AttrSyncScheduler tests — attribute-sync §5 priority and throttling.
//
// Coverage: token bucket bandwidth budget (§5.1), entity priority ordering (§5.2),
//       min_interval throttling tiers (§5.3), starvation protection (§5.2).
#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

#include "apollo/game/attrsync/attr_sync_manager.hpp"
#include "apollo/game/attrsync/attr_sync_scheduler.hpp"

using namespace apollo::game::attrsync;

namespace {

constexpr std::uint64_t kViewer = 100;
constexpr std::uint64_t kEntityA = 2001;
constexpr std::uint64_t kEntityB = 2002;

AttrSyncManager make_manager() {
    AttrSyncManager mgr;
    mgr.register_entity(kEntityA);
    mgr.register_entity(kEntityB);
    // Pre-seed attr 0 (after the world state exists, a viewer entering the field → subsequent changes
    // take the delta path, avoiding acked==0 triggering a snapshot switch)
    mgr.set_attribute(kEntityA, 0, 0);
    mgr.set_attribute(kEntityB, 0, 0);
    // viewer enters the field (collect requires the viewer state to already exist)
    mgr.on_viewer_enter(kViewer, kEntityA);
    mgr.on_viewer_enter(kViewer, kEntityB);
    return mgr;
}

}  // namespace

// ── §5.1 token bucket ─────────────────────────────────────────────

TEST(AttrSyncScheduler, TokenBucketRefillsPerTick) {
    auto mgr = make_manager();
    AttrSyncScheduler sched(mgr);
    sched.set_bandwidth_budget(10);  // a single frame is ~9 bytes: each tick only fits 1 frame

    mgr.set_attribute(kEntityA, 1, 100);
    mgr.set_attribute(kEntityB, 1, 200);

    auto t0 = sched.schedule(kViewer, {kEntityA, kEntityB});
    EXPECT_EQ(t0.size(), 1u);  // budget only fits 1 frame

    sched.advance_tick();
    auto t1 = sched.schedule(kViewer, {kEntityA, kEntityB});
    EXPECT_EQ(t1.size(), 1u);  // budget refills, the second frame is sent
}

TEST(AttrSyncScheduler, NoBudgetNoSend) {
    auto mgr = make_manager();
    AttrSyncScheduler sched(mgr);
    sched.set_bandwidth_budget(0);

    mgr.set_attribute(kEntityA, 1, 100);
    auto frames = sched.schedule(kViewer, {kEntityA});
    EXPECT_TRUE(frames.empty());
}

TEST(AttrSyncScheduler, NoChangesNoFrame) {
    auto mgr = make_manager();
    AttrSyncScheduler sched(mgr);
    sched.set_bandwidth_budget(1024);

    // no entity attribute changes → collect returns empty → the scheduler produces no frames
    auto frames = sched.schedule(kViewer, {kEntityA});
    EXPECT_TRUE(frames.empty());
}

// ── §5.2 entity priority ──────────────────────────────────────────

TEST(AttrSyncScheduler, PriorityOrdersImportanceFirst) {
    auto mgr = make_manager();
    AttrSyncScheduler sched(mgr);
    sched.set_bandwidth_budget(1024);  // both frames fit → check order
    sched.set_entity_importance(kEntityB, 200);  // B's importance is higher than A (default 0)

    mgr.set_attribute(kEntityA, 1, 100);
    mgr.set_attribute(kEntityB, 1, 200);

    auto frames = sched.schedule(kViewer, {kEntityA, kEntityB});
    ASSERT_EQ(frames.size(), 2u);
    EXPECT_EQ(frames[0].entity_id, kEntityB);  // higher priority is sent first
    EXPECT_EQ(frames[1].entity_id, kEntityA);
}

TEST(AttrSyncScheduler, HigherDirtyCountBreaksTie) {
    auto mgr = make_manager();
    AttrSyncScheduler sched(mgr);
    sched.set_bandwidth_budget(1024);
    // same importance (default 0), the one with more dirty attrs wins
    mgr.set_attribute(kEntityA, 1, 100);
    mgr.set_attribute(kEntityA, 2, 100);
    mgr.set_attribute(kEntityB, 1, 200);

    auto frames = sched.schedule(kViewer, {kEntityA, kEntityB});
    ASSERT_EQ(frames.size(), 2u);
    EXPECT_EQ(frames[0].entity_id, kEntityA);  // A has 2 dirty, B has 1
    EXPECT_EQ(frames[1].entity_id, kEntityB);
}

// ── §5.3 min_interval throttling ──────────────────────────────────

TEST(AttrSyncScheduler, MinIntervalThrottlesLowFrequency) {
    auto mgr = make_manager();
    AttrSyncScheduler sched(mgr);
    sched.set_bandwidth_budget(1024);
    sched.set_min_interval(kEntityA, 4);  // send at most once every 4 ticks

    mgr.set_attribute(kEntityA, 1, 100);

    // tick 0: first send (last_sent starts at -∞, so the interval is satisfied)
    auto t0 = sched.schedule(kViewer, {kEntityA});
    ASSERT_EQ(t0.size(), 1u);

    // ticks 1-3: still inside the throttle window, no send
    for (int i = 0; i < 3; ++i) {
        sched.advance_tick();
        mgr.set_attribute(kEntityA, 1, 100 + i);  // keep it changing
        auto frames = sched.schedule(kViewer, {kEntityA});
        EXPECT_TRUE(frames.empty());
    }

    // tick 4: window elapsed, send
    sched.advance_tick();
    auto t4 = sched.schedule(kViewer, {kEntityA});
    EXPECT_EQ(t4.size(), 1u);
}

TEST(AttrSyncScheduler, InstantBypassesMinInterval) {
    auto mgr = make_manager();
    AttrSyncScheduler sched(mgr);
    sched.set_bandwidth_budget(1024);
    sched.set_min_interval(kEntityA, 0);  // INSTANT: send every tick

    mgr.set_attribute(kEntityA, 1, 100);
    EXPECT_EQ(sched.schedule(kViewer, {kEntityA}).size(), 1u);

    sched.advance_tick();
    mgr.set_attribute(kEntityA, 1, 200);
    EXPECT_EQ(sched.schedule(kViewer, {kEntityA}).size(), 1u);  // no throttling
}

// ── §5.2 starvation protection ────────────────────────────────────

TEST(AttrSyncScheduler, StarvationForcesSend) {
    auto mgr = make_manager();
    AttrSyncScheduler sched(mgr);
    sched.set_bandwidth_budget(1024);
    sched.set_min_interval(kEntityA, 100);  // heavy throttling
    sched.set_max_defer_ticks(3);            // but deferred at most 3 ticks

    mgr.set_attribute(kEntityA, 1, 100);
    EXPECT_EQ(sched.schedule(kViewer, {kEntityA}).size(), 1u);  // sent on the first tick

    // ticks 1-2: inside the throttle window, deferred (starvation threshold not exceeded)
    for (int i = 0; i < 2; ++i) {
        sched.advance_tick();
        mgr.set_attribute(kEntityA, 1, 100 + i);
        EXPECT_TRUE(sched.schedule(kViewer, {kEntityA}).empty());
    }

    // tick 3: defer reached max_defer → forced send
    sched.advance_tick();
    auto forced = sched.schedule(kViewer, {kEntityA});
    EXPECT_EQ(forced.size(), 1u);
}

// ── merge semantics ───────────────────────────────────────────────

TEST(AttrSyncScheduler, LastWriteWinsMergesJitter) {
    auto mgr = make_manager();
    AttrSyncScheduler sched(mgr);
    sched.set_bandwidth_budget(1024);
    sched.set_min_interval(kEntityA, 0);

    // multiple changes within one tick → collect produces only 1 frame (last-write-wins)
    mgr.set_attribute(kEntityA, 1, 100);
    mgr.set_attribute(kEntityA, 1, 150);
    mgr.set_attribute(kEntityA, 1, 200);

    auto frames = sched.schedule(kViewer, {kEntityA});
    ASSERT_EQ(frames.size(), 1u);
    ASSERT_EQ(frames[0].deltas.size(), 1u);
    EXPECT_EQ(frames[0].deltas[0].value, 200);  // final value
}

// ── frame content checks ──────────────────────────────────────────

TEST(AttrSyncScheduler, EmittedFrameCarriesDeltas) {
    auto mgr = make_manager();
    AttrSyncScheduler sched(mgr);
    sched.set_bandwidth_budget(1024);

    mgr.set_attribute(kEntityA, 7, 42);
    auto frames = sched.schedule(kViewer, {kEntityA});
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(frames[0].entity_id, kEntityA);
    EXPECT_FALSE(frames[0].is_snapshot);
    ASSERT_EQ(frames[0].deltas.size(), 1u);
    EXPECT_EQ(frames[0].deltas[0].attr_id, 7u);
    EXPECT_EQ(frames[0].deltas[0].value, 42);
}

TEST(AttrSyncScheduler, ScheduleTracksPerViewer) {
    auto mgr = make_manager();
    AttrSyncScheduler sched(mgr);
    sched.set_bandwidth_budget(1024);
    sched.set_min_interval(kEntityA, 2);

    constexpr std::uint64_t kViewer2 = 999;
    mgr.on_viewer_enter(kViewer2, kEntityA);
    mgr.set_attribute(kEntityA, 1, 100);

    // viewer 1 sends
    EXPECT_EQ(sched.schedule(kViewer, {kEntityA}).size(), 1u);

    sched.advance_tick();
    // viewer 2 has an independent throttle window: still allowed to send
    EXPECT_EQ(sched.schedule(kViewer2, {kEntityA}).size(), 1u);

    // viewer 1 is still inside its window
    EXPECT_TRUE(sched.schedule(kViewer, {kEntityA}).empty());
}
