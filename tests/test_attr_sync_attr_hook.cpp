// AttrSyncManager attr hook window tests — scripting-lua §5.1 wiring (attrsync side).
//
// Coverage:
//   - window timing: set_attribute records → apply_attr_hook revises → collect carries revised values
//   - dedup: multiple writes to the same (entity,attr) in one tick converge to first-old / last-new
//   - unrevised entries (off-whitelist / budget-skipped / error keeps original / nil) pass through unchanged
//   - revisions go through the regular write path (values/dirty/history/sink, two log entries)
//   - idempotence: a second apply in the same tick is a no-op
//   - revisions do not re-enter the window (no reprocessing next tick, preventing an infinite loop)
//   - zero overhead when empty: no hook means nothing recorded
//   - write order preserved
#include <cstdint>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "apollo/game/attrsync/attr_sync_manager.hpp"

using namespace apollo::game::attrsync;

namespace {

AttrSyncManager make_manager() {
    AttrSyncManager mgr;
    mgr.register_entity(1001);
    mgr.register_entity(1002);
    return mgr;
}

std::vector<AttrDelta> deltas_for(const std::vector<AttrSyncFrame>& frames,
                                  std::uint32_t attr_id) {
    std::vector<AttrDelta> out;
    for (const auto& f : frames) {
        for (const auto& d : f.deltas) {
            if (d.attr_id == attr_id) {
                out.push_back(d);
            }
        }
    }
    return out;
}

}  // namespace

TEST(AttrSyncManagerAttrHook, RevisesValueBeforeCollect) {
    auto mgr = make_manager();
    mgr.set_attr_hook([](std::vector<AttrSyncManager::HookChange>& changes) {
        for (auto& c : changes) {
            if (c.attr_id == 3) {
                c.new_value += 1;
            }
        }
    });

    mgr.set_attribute(1001, 3, 20);
    mgr.apply_attr_hook();
    EXPECT_EQ(mgr.get_attribute(1001, 3), 21);  // storage already holds the revised value

    mgr.on_viewer_enter_collect(100, 1001);  // take the snapshot baseline first
    mgr.set_attribute(1001, 3, 30);
    mgr.apply_attr_hook();
    auto frames = mgr.collect(100, 1001);
    ASSERT_EQ(frames.size(), 1u);
    auto deltas = deltas_for(frames, 3);
    // two steps for the same change in one tick (write + revision) → the builder's last-write-wins
    // converges them into a single final value
    ASSERT_EQ(deltas.size(), 1u);
    EXPECT_EQ(deltas[0].value, 31);
    EXPECT_EQ(deltas[0].change_n, 2u);
    EXPECT_EQ(mgr.get_attribute(1001, 3), 31);
}

TEST(AttrSyncManagerAttrHook, DedupesMultiWriteFirstOldLastNew) {
    auto mgr = make_manager();
    std::vector<std::pair<std::int64_t, std::int64_t>> seen;
    mgr.set_attr_hook([&](std::vector<AttrSyncManager::HookChange>& changes) {
        for (const auto& c : changes) {
            seen.push_back({c.old_value, c.new_value});
        }
    });

    mgr.set_attribute(1001, 3, 10);
    mgr.set_attribute(1001, 3, 30);  // second write to the same attr in the same tick
    mgr.apply_attr_hook();

    ASSERT_EQ(seen.size(), 1u);   // deduped into one entry
    EXPECT_EQ(seen[0].first, 0);   // first old = value before the tick (unset = 0)
    EXPECT_EQ(seen[0].second, 30); // last new
}

TEST(AttrSyncManagerAttrHook, UnmodifiedEntriesKept) {
    auto mgr = make_manager();
    mgr.set_attr_hook([](std::vector<AttrSyncManager::HookChange>& changes) {
        for (auto& c : changes) {
            if (c.attr_id == 3) {
                c.new_value += 1;  // only revise entries inside the whitelist
            }
        }
    });

    mgr.set_attribute(1001, 3, 20);
    mgr.set_attribute(1001, 7, 5);
    mgr.apply_attr_hook();

    EXPECT_EQ(mgr.get_attribute(1001, 3), 21);
    EXPECT_EQ(mgr.get_attribute(1001, 7), 5);  // unrevised value passes through unchanged
}

TEST(AttrSyncManagerAttrHook, RevisionFiresChangeSink) {
    auto mgr = make_manager();
    std::vector<std::pair<std::uint32_t, std::int64_t>> log;
    mgr.set_change_sink([&log](std::uint64_t, std::uint32_t aid, std::int64_t v) {
        log.push_back({aid, v});
    });
    mgr.set_attr_hook([](std::vector<AttrSyncManager::HookChange>& changes) {
        for (auto& c : changes) {
            c.new_value += 1;
        }
    });

    mgr.set_attribute(1001, 3, 42);
    mgr.apply_attr_hook();

    ASSERT_EQ(log.size(), 2u);
    EXPECT_EQ(log[0].first, 3u);
    EXPECT_EQ(log[0].second, 42);  // on write
    EXPECT_EQ(log[1].first, 3u);
    EXPECT_EQ(log[1].second, 43);  // on revision
}

TEST(AttrSyncManagerAttrHook, IdempotentWithinTick) {
    auto mgr = make_manager();
    int calls = 0;
    mgr.set_attr_hook([&](std::vector<AttrSyncManager::HookChange>&) { ++calls; });

    mgr.set_attribute(1001, 1, 10);
    mgr.apply_attr_hook();
    mgr.apply_attr_hook();  // second call in the same tick
    EXPECT_EQ(calls, 1);    // the change set is empty once taken, so the second call is a no-op
}

TEST(AttrSyncManagerAttrHook, RevisionNotReprocessedNextTick) {
    auto mgr = make_manager();
    int calls = 0;
    mgr.set_attr_hook([&](std::vector<AttrSyncManager::HookChange>& changes) {
        ++calls;
        for (auto& c : changes) {
            c.new_value += 1;
        }
    });

    mgr.set_attribute(1001, 3, 20);
    mgr.apply_attr_hook();  // → 21
    EXPECT_EQ(calls, 1);

    mgr.set_attribute(1001, 3, 50);  // a new write on the next tick
    mgr.apply_attr_hook();            // → 51
    EXPECT_EQ(calls, 2);              // only the new write fires; the revised value did not re-enter the window
    EXPECT_EQ(mgr.get_attribute(1001, 3), 51);
}

TEST(AttrSyncManagerAttrHook, NoHookZeroOverhead) {
    auto mgr = make_manager();
    mgr.set_attribute(1001, 1, 10);
    mgr.set_attribute(1001, 2, 20);
    mgr.apply_attr_hook();  // no hook → empty no-op
    EXPECT_EQ(mgr.get_attribute(1001, 1), 10);
    EXPECT_EQ(mgr.get_attribute(1001, 2), 20);
}

TEST(AttrSyncManagerAttrHook, ClearStopsWindow) {
    auto mgr = make_manager();
    int calls = 0;
    mgr.set_attr_hook([&](std::vector<AttrSyncManager::HookChange>&) { ++calls; });

    mgr.clear_attr_hook();
    mgr.set_attribute(1001, 1, 10);
    mgr.apply_attr_hook();
    EXPECT_EQ(calls, 0);
    EXPECT_EQ(mgr.get_attribute(1001, 1), 10);
}

TEST(AttrSyncManagerAttrHook, PreservesWriteOrder) {
    auto mgr = make_manager();
    std::vector<std::pair<std::uint64_t, std::uint32_t>> order;
    mgr.set_attr_hook([&](std::vector<AttrSyncManager::HookChange>& changes) {
        for (const auto& c : changes) {
            order.push_back({c.entity, c.attr_id});
        }
    });

    mgr.set_attribute(1001, 1, 10);
    mgr.set_attribute(1002, 2, 20);
    mgr.set_attribute(1001, 3, 30);
    mgr.apply_attr_hook();

    ASSERT_EQ(order.size(), 3u);
    EXPECT_EQ(order[0], (std::pair<std::uint64_t, std::uint32_t>{1001, 1}));
    EXPECT_EQ(order[1], (std::pair<std::uint64_t, std::uint32_t>{1002, 2}));
    EXPECT_EQ(order[2], (std::pair<std::uint64_t, std::uint32_t>{1001, 3}));
}
