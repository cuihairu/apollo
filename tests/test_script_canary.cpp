// §3.2 Phase C canary observation-period primitives: observation window after
// canary commit + per-module fault counting + over-threshold verdict.
// promote/rollback belongs to the control face driving existing faces
// (commit_module/rollback_module).

#include "apollo/script/module_canary.hpp"
#include "apollo/script/script_runtime.hpp"

#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace apollo::script;

namespace {

ScriptConfig canary_config() {
    ScriptConfig c;
    c.instruction_budget = 100000;
    c.memory_limit_bytes = 1 << 20;
    return c;
}

// Tick advance + drive observation (test mirror of the control face's two
// per-tick actions).
void drive_ticks(ScriptRuntime& rt, ModuleCanary& canary, std::uint64_t n) {
    for (std::uint64_t i = 0; i < n; ++i) {
        rt.set_tick(rt.current_tick() + 1);
        canary.tick();
    }
}

TEST(ModuleCanary, HealthyModuleCompletesWindow) {
    ScriptRuntime rt(canary_config());
    ASSERT_TRUE(rt.swap_module({"math", 1, {}},
                               "return { onTick = function() end, smoke = function() return true end }"));
    ModuleCanary canary(rt, "math", CanaryParams{10, 0});
    canary.begin();
    drive_ticks(rt, canary, 5);
    EXPECT_FALSE(canary.finished());  // window not full yet
    drive_ticks(rt, canary, 5);
    EXPECT_TRUE(canary.finished());
    EXPECT_TRUE(canary.healthy());
    EXPECT_EQ(canary.window_faults(), 0u);
}

TEST(ModuleCanary, FaultBeyondThresholdFailsEarly) {
    ScriptRuntime rt(canary_config());
    ASSERT_TRUE(rt.swap_module({"math", 1, {}},
                               "return { onTick = function() end, smoke = function() return true end }"));
    ModuleCanary canary(rt, "math", CanaryParams{100, 0});
    canary.begin();
    rt.set_tick(rt.current_tick() + 1);
    EXPECT_FALSE(rt.call_module("math", "onTick2"));  // missing handler = attributed fault on the module
    canary.tick();
    EXPECT_TRUE(canary.finished());  // ends early past the threshold (without waiting for a full window)
    EXPECT_FALSE(canary.healthy());
    EXPECT_EQ(canary.window_faults(), 1u);
}

TEST(ModuleCanary, FaultsBeforeBeginNotCounted) {
    ScriptRuntime rt(canary_config());
    ASSERT_TRUE(rt.swap_module({"math", 1, {}}, "return { smoke = function() return true end }"));
    // Pre-existing faults from before begin (not produced in this window) are not counted.
    rt.set_tick(1);
    EXPECT_FALSE(rt.call_module("math", "ghost"));
    rt.set_tick(2);  // advance to the next beat before begin — the tick 1 fault is strictly before the window
    ModuleCanary canary(rt, "math", CanaryParams{10, 0});
    canary.begin();  // begin_tick = 2, so the tick 1 fault is outside the window
    drive_ticks(rt, canary, 10);
    EXPECT_TRUE(canary.healthy());
    EXPECT_EQ(canary.window_faults(), 0u);
}

TEST(ModuleCanary, OtherModuleFaultsNotAttributed) {
    ScriptRuntime rt(canary_config());
    ASSERT_TRUE(rt.swap_module({"math", 1, {}}, "return { smoke = function() return true end }"));
    ASSERT_TRUE(rt.swap_module({"net", 1, {}}, "return { smoke = function() return true end }"));
    ModuleCanary canary(rt, "math", CanaryParams{10, 0});
    canary.begin();
    rt.set_tick(rt.current_tick() + 1);
    EXPECT_FALSE(rt.call_module("net", "ghost"));  // attributed to net, not math
    canary.tick();
    drive_ticks(rt, canary, 9);
    EXPECT_TRUE(canary.finished());
    EXPECT_TRUE(canary.healthy());
    EXPECT_EQ(canary.window_faults(), 0u);
}

TEST(ModuleCanary, UnhealthyCanaryLeadsToRollback) {
    // Full Phase C loop: v1 healthy → swap to v2 (onTick judged bad) → canary
    // judges unhealthy → control face drives rollback → version back to 1
    // and handler back to normal.
    ScriptRuntime rt(canary_config());
    const std::string good =
        "return { onTick = function() end, smoke = function() return true end }";
    const std::string bad =
        "return { onTick = function() error('canary break') end, smoke = function() return true end }";
    ASSERT_TRUE(rt.swap_module({"math", 1, {}}, good));
    EXPECT_TRUE(rt.call_module("math", "onTick"));

    ASSERT_TRUE(rt.swap_module({"math", 2, {}}, bad));
    ModuleCanary canary(rt, "math", CanaryParams{600, 0});
    canary.begin();
    rt.set_tick(rt.current_tick() + 1);
    EXPECT_FALSE(rt.call_module("math", "onTick"));  // v2 onTick runtime error
    canary.tick();
    ASSERT_TRUE(canary.finished());
    ASSERT_FALSE(canary.healthy());

    // Control face drives the rollback per verdict (using the existing
    // rollback_module face).
    EXPECT_TRUE(rt.rollback_module("math"));
    EXPECT_EQ(rt.active_modules()["math"], 1u);  // active version back to 1
    EXPECT_TRUE(rt.call_module("math", "onTick"));  // back to normal
}

TEST(ModuleCanary, PendingBeforeBeginNotFinished) {
    ScriptRuntime rt(canary_config());
    ASSERT_TRUE(rt.swap_module({"math", 1, {}}, "return { smoke = function() return true end }"));
    ModuleCanary canary(rt, "math", CanaryParams{10, 0});
    EXPECT_FALSE(canary.finished());  // not full before begin
    canary.begin();
    EXPECT_FALSE(canary.finished());
}

}  // namespace
