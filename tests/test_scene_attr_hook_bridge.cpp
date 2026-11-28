// Scene × ScriptRuntime §5.1 hook-window adapter-bridge tests (scripting-lua host wiring batch).
//
// Coverage:
//   - tick executes the hook window at the end of Recalc / before Collect: revised values enter
//     storage via the regular write path, and collect emits the post-revision delta
//     (end-to-end: write → window → collect)
//   - the whitelist comes from the contract table (contract.write_whitelist feeds the window;
//     values outside the whitelist keep their original value)
//   - exhausted frame budget skips; after the BudgetFlush phase returns it, the next tick resumes
//   - hook errors keep the original value + the fault event carries the Scene tick number
//     (accounted by set_tick)
//   - no script attach means zero overhead (original values pass through, no window)
//   - detach_script stops the window (later writes pass through)
//   - attach order is irrelevant (script before attrsync bridges identically)
//
// Bridge seam: attrsync's injected hook (HookChange) → ScriptRuntime::run_attr_hook_window
// (AttrChange snapshot copies) → revised values written back into HookChange (recorded through
// attrsync's regular write path).

#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>

#include "apollo/game/attrsync/attr_sync_manager.hpp"
#include "apollo/game/world/scene.hpp"
#include "apollo/script/script_runtime.hpp"

using namespace apollo::game::attrsync;
using apollo::game::world::Scene;
using apollo::script::ScriptConfig;
using apollo::script::ScriptFaultEvent;
using apollo::script::ScriptRuntime;

namespace {

constexpr std::uint64_t kViewer = 8201;
constexpr std::uint64_t kSubject = 8202;

// Contract: the whitelist only admits attr 3 (attr 7 sits outside it, as a control that keeps
// its original value).
constexpr const char* kContract = R"lua(
return {
  version = 7,
  routes = { [1001] = "onPing" },
  write_whitelist = { 3 },
}
)lua";

}  // namespace

class SceneScriptBridgeTest : public ::testing::Test {
protected:
    AttrSyncManager mgr;
    Scene scene{2u, "bridge"};
    ScriptRuntime rt;
    std::vector<ScriptFaultEvent> faults;
    std::vector<std::tuple<std::uint64_t, std::uint32_t, std::int64_t>> sink_log;

    void SetUp() override {
        rt.set_fault_sink([&](const ScriptFaultEvent& e) { faults.push_back(e); });
        mgr.set_change_sink([&](std::uint64_t e, std::uint32_t a, std::int64_t v) {
            sink_log.emplace_back(e, a, v);
        });
    }

    void boot(const std::string& hook_src, const std::string& contract = kContract) {
        // The contract route-integrity gate (§3.4) requires handlers in routes to be reachable —
        // load them together.
        const std::string src = "function onPing() end\n" + hook_src;
        ASSERT_TRUE(rt.call_string("boot", src));
        ASSERT_TRUE(rt.set_attr_hook("onAttrChanged"));
        ASSERT_TRUE(rt.load_contract(contract));
    }

    // Builds a view (ViewerState) so collect can emit a delta; bypasses the AOI layout to focus
    // on bridge behavior.
    void attach_both() {
        mgr.register_entity(kSubject);
        mgr.on_viewer_enter(kViewer, kSubject);
        scene.attach_attrsync(mgr);
        scene.attach_script(rt);
    }

    void attach_reversed() {
        mgr.register_entity(kSubject);
        scene.attach_script(rt);
        scene.attach_attrsync(mgr);
        mgr.on_viewer_enter(kViewer, kSubject);
    }
};

// ── window timing: executed at the end of Recalc, collect emits revised values ──

TEST_F(SceneScriptBridgeTest, TickAppliesRevisionBeforeCollect) {
    boot("function onAttrChanged(e, a, old, new) return new + 5 end");
    attach_both();

    mgr.set_attribute(kSubject, 3, 40);
    scene.tick(0.016);

    // The revision reaches storage through the regular write path.
    EXPECT_EQ(mgr.get_attribute(kSubject, 3), 45);
    // collect (Collect-phase semantics) receives the post-revision delta.
    const auto frames = mgr.collect(kViewer, kSubject);
    ASSERT_EQ(frames.size(), 1u);
    ASSERT_EQ(frames[0].deltas.size(), 1u);
    EXPECT_EQ(frames[0].deltas[0].attr_id, 3u);
    EXPECT_EQ(frames[0].deltas[0].value, 45);
    EXPECT_EQ(rt.stats().attr_hook_calls, 1u);
}

TEST_F(SceneScriptBridgeTest, WhitelistOutsideKeepsOriginal) {
    boot("function onAttrChanged(e, a, old, new) return new + 5 end");
    attach_both();

    mgr.set_attribute(kSubject, 7, 90);
    scene.tick(0.016);

    EXPECT_EQ(mgr.get_attribute(kSubject, 7), 90);
    EXPECT_EQ(rt.stats().attr_hook_calls, 0u);
    EXPECT_EQ(rt.stats().attr_hook_skipped_whitelist, 1u);
}

// ── frame budget: exhausted skips, restored by BudgetFlush so the next tick resumes ──

TEST_F(SceneScriptBridgeTest, FrameBudgetSkipsThenNextTickRestores) {
    boot("function onAttrChanged(e, a, old, new) return new + 5 end");
    attach_both();
    scene.set_attr_hook_frame_budget(0);  // budget 0 = the window is skipped entirely

    mgr.set_attribute(kSubject, 3, 40);
    scene.tick(0.016);
    EXPECT_EQ(mgr.get_attribute(kSubject, 3), 40);  // original value kept
    EXPECT_EQ(rt.stats().attr_hook_skipped_budget, 1u);
    EXPECT_EQ(rt.stats().attr_hook_calls, 0u);

    // Budget restored (the BudgetFlush phase of tick 1 already returned the frame account).
    scene.set_attr_hook_frame_budget(200000);
    mgr.set_attribute(kSubject, 3, 41);
    scene.tick(0.016);
    EXPECT_EQ(mgr.get_attribute(kSubject, 3), 46);
    EXPECT_EQ(rt.stats().attr_hook_calls, 1u);
}

// ── error isolation + set_tick accounting (fault event tick field = Scene tick number) ──

TEST_F(SceneScriptBridgeTest, HookFaultKeepsOriginalAndCarriesSceneTick) {
    boot("function onAttrChanged(e, a, old, new) error('hook fault') end");
    attach_both();

    mgr.set_attribute(kSubject, 3, 40);
    scene.tick(0.016);

    EXPECT_EQ(mgr.get_attribute(kSubject, 3), 40);  // original value kept
    ASSERT_EQ(rt.stats().attr_hook_faults, 1u);
    ASSERT_EQ(faults.size(), 1u);
    EXPECT_EQ(faults[0].kind, ScriptFaultEvent::Kind::kRuntime);
    EXPECT_EQ(faults[0].chunk, "onAttrChanged");
    EXPECT_EQ(faults[0].tick, 1u);  // accounted via Scene set_tick (first tick = 1)
}

// ── no-op load and stopped window ─────────────────────────────────────────

TEST_F(SceneScriptBridgeTest, NoScriptAttachedZeroOverhead) {
    boot("function onAttrChanged(e, a, old, new) return new + 5 end");
    mgr.register_entity(kSubject);
    mgr.on_viewer_enter(kViewer, kSubject);
    scene.attach_attrsync(mgr);  // no attach_script: no bridge, no window

    mgr.set_attribute(kSubject, 3, 40);
    scene.tick(0.016);

    EXPECT_FALSE(scene.script_attached());
    EXPECT_EQ(mgr.get_attribute(kSubject, 3), 40);
    EXPECT_EQ(rt.stats().attr_hook_calls, 0u);
    // The collect surface is unaffected (values pass through).
    const auto frames = mgr.collect(kViewer, kSubject);
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(frames[0].deltas[0].value, 40);
}

TEST_F(SceneScriptBridgeTest, DetachScriptStopsWindow) {
    boot("function onAttrChanged(e, a, old, new) return new + 5 end");
    attach_both();

    mgr.set_attribute(kSubject, 3, 40);
    scene.tick(0.016);
    EXPECT_EQ(mgr.get_attribute(kSubject, 3), 45);

    scene.detach_script();
    EXPECT_FALSE(scene.script_attached());

    mgr.set_attribute(kSubject, 3, 60);
    scene.tick(0.016);
    EXPECT_EQ(mgr.get_attribute(kSubject, 3), 60);  // pass-through
    EXPECT_EQ(rt.stats().attr_hook_calls, 1u);      // no new calls
}

TEST_F(SceneScriptBridgeTest, AttachOrderIndependent) {
    boot("function onAttrChanged(e, a, old, new) return new + 5 end");
    attach_reversed();  // script first, then attrsync

    mgr.set_attribute(kSubject, 3, 40);
    scene.tick(0.016);
    EXPECT_EQ(mgr.get_attribute(kSubject, 3), 45);
}
