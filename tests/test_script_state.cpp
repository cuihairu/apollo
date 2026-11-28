// ScriptRuntime read-only introspection of the state surface (scripting-lua.md §7.2).
//
// Coverage:
//   - GC surface: host allocf counter (enforcement ground truth) + Lua's own
//     view + read-only queries of incremental parameters
//   - hot-reload audit ring: success/rejection records (first from=0), tick
//     provenance, ring cap
//   - rollback records (from/to swapped)
//   - env snapshot: raw typed values, entry-cap truncation, absent module, no
//     metamethod triggering, value truncation
//   - raw probing on load paths: swap smoke test/onReload + contract structure
//     probing without triggering metamethods

#include <cstdint>
#include <string>

#include <gtest/gtest.h>

#include "apollo/script/script_runtime.hpp"

using namespace apollo::script;

namespace {

ScriptConfig make_config() {
    ScriptConfig cfg;
    cfg.instruction_budget = 100000;
    cfg.memory_limit_bytes = 1 << 20;
    return cfg;
}

std::string find_entry(const LuaEnvSnapshot& snap, const std::string& key) {
    for (const auto& e : snap.entries) {
        if (e.first == key) {
            return e.second;
        }
    }
    return "";
}

}  // namespace

// ── GC surface ─────────────────────────────────────────

TEST(ScriptState, GcStateHostViewAndParams) {
    ScriptRuntime rt(make_config());
    rt.call_string("t", "x = {} for i = 1, 50 do x[i] = tostring(i) end");
    const LuaGcState s = rt.gc_state();
    // Host allocf count = enforcement ground truth, same source as
    // memory_used.
    EXPECT_GT(s.used_bytes, 0u);
    EXPECT_EQ(s.used_bytes, rt.memory_used());
    EXPECT_EQ(s.limit_bytes, 1u << 20);
    // GC's own view (KiB) and incremental parameters (read-only query: pass -1
    // for value).
    EXPECT_GT(s.lua_gc_kib, 0u);
    EXPECT_GT(s.gc_pause, 0u);    // 5.5 line default 250 (percentile scale)
    EXPECT_GT(s.gc_stepmul, 0u);  // default 200
    EXPECT_GT(s.gc_stepsize, 0u);
    EXPECT_TRUE(s.gc_is_running);  // incremental mode defaults to running
}

// ── hot-reload audit ring ─────────────────────────────

TEST(ScriptState, ReloadHistorySuccessAndFailure) {
    ScriptRuntime rt(make_config());
    rt.set_tick(5);
    EXPECT_TRUE(rt.swap_module({"m", 41, {}}, "return { version = 41 }"));
    rt.set_tick(7);
    EXPECT_TRUE(rt.swap_module({"m", 42, {}}, "return { version = 42 }"));
    EXPECT_FALSE(rt.swap_module({"m", 43, {"ghost"}}, "return { version = 43 }"));

    const auto& h = rt.reload_history();
    ASSERT_EQ(h.size(), 3u);
    EXPECT_EQ(h[0].name, "m");
    EXPECT_EQ(h[0].from_version, 0u);  // first load
    EXPECT_EQ(h[0].to_version, 41u);
    EXPECT_TRUE(h[0].success);
    EXPECT_TRUE(h[0].reason.empty());
    EXPECT_EQ(h[0].tick, 5u);  // tick provenance fed by the host
    EXPECT_EQ(h[1].from_version, 41u);
    EXPECT_EQ(h[1].to_version, 42u);
    EXPECT_EQ(h[1].tick, 7u);
    EXPECT_FALSE(h[2].success);
    EXPECT_EQ(h[2].reason, "missing dependency: ghost");
}

TEST(ScriptState, ReloadHistoryFailureReasons) {
    ScriptRuntime rt(make_config());
    rt.swap_module({"quest", 1, {}}, "return { version = 1 }");  // for dependency validation
    rt.swap_module({"a", 1, {}}, "return { = broken");           // compile error
    rt.swap_module({"b", 1, {}}, "error('boom')");               // eval error
    rt.swap_module({"c", 1, {}}, "return 42");                   // non-table
    rt.swap_module({"d", 1, {}},                                 // smoke rejection
                   "return { smoke = function() return false end }");
    // Oversized rejection reason truncated (256 + "...").
    const std::string long_dep(300, 'z');
    rt.swap_module({"e", 1, {long_dep}}, "return {}");

    const auto& h = rt.reload_history();
    ASSERT_EQ(h.size(), 6u);
    EXPECT_TRUE(h[0].success);
    EXPECT_NE(h[1].reason.find("compile error: "), std::string::npos);
    EXPECT_NE(h[2].reason.find("eval error: "), std::string::npos);
    EXPECT_NE(h[2].reason.find("boom"), std::string::npos);
    EXPECT_EQ(h[3].reason, "module did not return a table");
    EXPECT_EQ(h[4].reason, "module smoke check failed");
    EXPECT_EQ(h[5].reason.size(), 259u);
    EXPECT_EQ(h[5].reason.substr(256), "...");
}

TEST(ScriptState, RollbackRecorded) {
    ScriptRuntime rt(make_config());
    rt.swap_module({"m", 1, {}}, "return { version = 1 }");
    rt.swap_module({"m", 2, {}}, "return { version = 2 }");
    ASSERT_TRUE(rt.rollback_module("m"));

    const auto& h = rt.reload_history();
    ASSERT_EQ(h.size(), 3u);
    EXPECT_TRUE(h[2].success);
    EXPECT_EQ(h[2].from_version, 2u);
    EXPECT_EQ(h[2].to_version, 1u);
    EXPECT_EQ(h[2].reason, "rollback");
}

TEST(ScriptState, ReloadHistoryRingCap) {
    ScriptRuntime rt(make_config());
    for (std::uint64_t i = 1; i <= 70; ++i) {
        ASSERT_TRUE(rt.swap_module({"m", i, {}}, "return { version = " +
                                                       std::to_string(i) + " }"));
    }
    const auto& h = rt.reload_history();
    EXPECT_EQ(h.size(), 64u);  // ring cap: oldest dropped
    EXPECT_EQ(h.front().from_version, 6u);
    EXPECT_EQ(h.front().to_version, 7u);
    EXPECT_EQ(h.back().to_version, 70u);
}

// ── env snapshot ──────────────────────────────────────

TEST(ScriptState, EnvSnapshotPrimitives) {
    ScriptRuntime rt(make_config());
    ASSERT_TRUE(rt.swap_module({"cfg", 1, {}}, R"(
return {
    str = "hello",
    num = 42,
    ratio = 3.5,
    flag = true,
    [7] = "seven",
    sub = {},
    fn = function() end,
}
)"));
    const LuaEnvSnapshot snap = rt.env_snapshot("cfg", 64);
    EXPECT_TRUE(snap.found);
    EXPECT_FALSE(snap.truncated);
    EXPECT_EQ(snap.entries.size(), 7u);
    EXPECT_EQ(find_entry(snap, "str"), "hello");
    EXPECT_EQ(find_entry(snap, "num"), "42");    // integers do not go through string conversion
    EXPECT_EQ(find_entry(snap, "ratio"), "3.5");
    EXPECT_EQ(find_entry(snap, "flag"), "true");
    EXPECT_EQ(find_entry(snap, "7"), "seven");   // integer keys rendered as usual
    EXPECT_EQ(find_entry(snap, "sub"), "<table>");
    EXPECT_EQ(find_entry(snap, "fn"), "<function>");
}

TEST(ScriptState, EnvSnapshotEntryCap) {
    ScriptRuntime rt(make_config());
    ASSERT_TRUE(rt.swap_module({"big", 1, {}}, R"(
return { k1 = 1, k2 = 2, k3 = 3, k4 = 4, k5 = 5,
         k6 = 6, k7 = 7, k8 = 8, k9 = 9, k10 = 10 }
)"));
    const LuaEnvSnapshot capped = rt.env_snapshot("big", 3);
    EXPECT_TRUE(capped.found);
    EXPECT_TRUE(capped.truncated);
    EXPECT_EQ(capped.entries.size(), 3u);
    const LuaEnvSnapshot full = rt.env_snapshot("big", 20);
    EXPECT_TRUE(full.found);
    EXPECT_FALSE(full.truncated);
    EXPECT_EQ(full.entries.size(), 10u);
}

TEST(ScriptState, EnvSnapshotAbsentModule) {
    ScriptRuntime rt(make_config());
    const LuaEnvSnapshot snap = rt.env_snapshot("nope", 16);
    EXPECT_FALSE(snap.found);
    EXPECT_TRUE(snap.entries.empty());
    // Zero cap and empty name are always not-found.
    rt.swap_module({"cfg", 1, {}}, "return { a = 1 }");
    EXPECT_FALSE(rt.env_snapshot("cfg", 0).found);
    EXPECT_FALSE(rt.env_snapshot("", 16).found);
    // A global of the same name that is not a table (call_string attached a
    // global scalar) -> not found.
    rt.call_string("t", "scalar = 7");
    EXPECT_FALSE(rt.env_snapshot("scalar", 16).found);
}

TEST(ScriptState, EnvSnapshotSkipsMetamethods) {
    ScriptRuntime rt(make_config());
    // __pairs/__index/__tostring raise an error if touched -- raw traversal +
    // typed value reads never call Lua functions or go through metamethods
    // (§7.2 read-only discipline).
    ASSERT_TRUE(rt.swap_module({"m", 1, {}}, R"(
local t = { real = "value", n = 5 }
setmetatable(t, {
    __pairs = function() error("__pairs must not fire") end,
    __index = function() error("__index must not fire") end,
    __tostring = function() error("__tostring must not fire") end,
})
return t
)"));
    const LuaEnvSnapshot snap = rt.env_snapshot("m", 16);
    EXPECT_TRUE(snap.found);
    EXPECT_EQ(snap.entries.size(), 2u);
    EXPECT_EQ(find_entry(snap, "real"), "value");
    EXPECT_EQ(find_entry(snap, "n"), "5");
}

TEST(ScriptState, EnvSnapshotValueCap) {
    ScriptRuntime rt(make_config());
    ASSERT_TRUE(rt.swap_module({"m", 1, {}},
                               "return { big = string.rep('a', 1000) }"));
    const LuaEnvSnapshot snap = rt.env_snapshot("m", 16);
    EXPECT_TRUE(snap.found);
    // Oversized value truncated: first 512 chars + truncation marker.
    const std::string v = find_entry(snap, "big");
    EXPECT_EQ(v.size(), 512u + 14u);
    EXPECT_EQ(v.substr(0, 512), std::string(512, 'a'));
    EXPECT_EQ(v.substr(512), "...(truncated)");
}

// ── raw probing on load paths (shared discipline for swap/contract) ───

TEST(ScriptState, ContractLoadSurvivesHostileMetatable) {
    ScriptRuntime rt(make_config());
    ASSERT_TRUE(rt.call_string("env", "function onChat() end"));
    // Structure probing and array reads of routes/write_whitelist/version are
    // all raw -- a hostile __index error can no longer escape the protected
    // zone (a bare lua_getfield would crash the process).
    EXPECT_TRUE(rt.load_contract(R"(
local t = setmetatable(
    { version = 1, routes = { [1001] = 'onChat' }, write_whitelist = { 3 } },
    { __index = function() error("__index must not fire") end })
return t
)"));
    EXPECT_EQ(rt.contract_version(), 1u);
    const auto routes = rt.contract_routes();
    ASSERT_EQ(routes.size(), 1u);
    EXPECT_EQ(routes.at(1001), "onChat");
    EXPECT_EQ(rt.contract_write_whitelist(), (std::vector<std::uint64_t>{3}));
}

// ── raw discipline for host-side global access (a script may attach an _ENV
// metatable at runtime) ──

TEST(ScriptState, HostileEnvMetatableSurvivesHostPaths) {
    ScriptRuntime rt(make_config());
    ASSERT_TRUE(rt.swap_module({"m", 1, {}}, "return { f = function() end }"));
    // _ENV gets hostile __index/__newindex errors -- thereafter every
    // host-side global access (call_module/get_global_*/set_global_string/
    // swap commit) goes raw.
    ASSERT_TRUE(rt.call_string("poison", R"(
setmetatable(_ENV, {
    __index = function() error("__index must not fire") end,
    __newindex = function() error("__newindex must not fire") end,
})
)"));
    EXPECT_TRUE(rt.call_module("m", "f"));                  // raw module + function lookup
    EXPECT_FALSE(rt.call_module("m", "ghost"));             // missing handler records fault
    EXPECT_FALSE(rt.call_global("nosuch"));
    EXPECT_EQ(rt.get_global_string("x"), "");
    EXPECT_FALSE(rt.get_global_bool("x"));
    rt.set_global_string("x", "v");                         // raw write bypasses __newindex
    EXPECT_EQ(rt.get_global_string("x"), "v");
    EXPECT_TRUE(rt.swap_module({"m", 2, {}}, "return {}"));  // swap commit raw
    EXPECT_TRUE(rt.env_snapshot("m", 4).found);             // snapshot surface raw
}

TEST(ScriptState, HostileModuleMetatableSurvivesCallPath) {
    ScriptRuntime rt(make_config());
    ASSERT_TRUE(rt.swap_module({"m", 1, {}}, "return { f = function() end }"));
    ASSERT_TRUE(rt.swap_module({"m", 2, {}}, "return { f = function() end }"));  // frozen zone = v1
    // After loading, the module table gets a hostile metatable attached (load-time
    // probing cannot see runtime table mutation).
    ASSERT_TRUE(rt.call_string("poison", R"(
setmetatable(m, { __index = function() error("__index must not fire") end })
)"));
    EXPECT_TRUE(rt.call_module("m", "f"));       // own field hits via raw
    EXPECT_FALSE(rt.call_module("m", "ghost"));  // missing handler records fault without crashing
    // The contract-route integrity gate goes through resolve_handler: a hostile
    // module missing the function -> swap rejected without crashing.
    ASSERT_TRUE(rt.call_string("env", "function onChat() end"));
    EXPECT_FALSE(rt.load_contract(
        "return { routes = { [1001] = 'm.ghost' } }"));
    EXPECT_TRUE(rt.rollback_module("m"));        // rollback commit raw
    EXPECT_EQ(rt.module_version("m"), 1u);
}

TEST(ScriptState, HostPathsKeepStackBalanced) {
    // raw_setglobal stack semantics regression: zero stack residue after host
    // global writes/reads (leftover values would pollute the eval statement
    // path's result surface - first exposed on the sanitizer tree).
    ScriptRuntime rt(make_config());
    rt.set_global_string("a", "1");
    rt.set_global_string("b", "2");
    EXPECT_EQ(rt.get_global_string("a"), "1");
    ASSERT_TRUE(rt.swap_module({"m", 1, {}}, "return {}"));
    ASSERT_TRUE(rt.swap_module({"m", 2, {}}, "return {}"));
    ASSERT_TRUE(rt.rollback_module("m"));
    std::string out;
    EXPECT_TRUE(rt.eval_debug("x = 5", out));
    EXPECT_TRUE(out.empty());  // statement path returns nothing (stack residue would fail this assert)
    EXPECT_EQ(lua_gettop(rt.raw()), 0);
}

// ── §7.3 profile attribution (call-boundary bucketing + over-budget event
// state surface) ──

namespace {
const ProfileBucket* find_bucket(const std::vector<ProfileBucket>& snap,
                                 const std::string& chunk) {
    for (const auto& b : snap) {
        if (b.chunk == chunk) {
            return &b;
        }
    }
    return nullptr;
}
}  // namespace

TEST(ScriptState, ProfileCallStringBucket) {
    ScriptRuntime rt(make_config());
    EXPECT_TRUE(rt.call_string("hot", "for i = 1, 15000 do end"));  // within budget, past the 10k quantization step
    const auto snap = rt.profile_snapshot();
    const auto* b = find_bucket(snap, "hot");
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(b->calls, 1u);
    EXPECT_GT(b->instructions, 0u);   // coarse check: 10k-step quantization
    EXPECT_GT(b->wall_us, 0u);        // host-side steady clock
}

TEST(ScriptState, ProfileCallModuleBucket) {
    ScriptRuntime rt(make_config());
    ASSERT_TRUE(rt.swap_module({"quest", 1, {}}, "return { onTick = function() end }"));
    EXPECT_TRUE(rt.call_module("quest", "onTick"));
    EXPECT_TRUE(rt.call_module("quest", "onTick"));
    EXPECT_FALSE(rt.call_module("quest", "ghost"));  // failed lookup: no execution, no record
    const auto snap = rt.profile_snapshot();
    const auto* b = find_bucket(snap, "quest");
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(b->calls, 2u);
}

TEST(ScriptState, ProfileCallRouteBucket) {
    ScriptRuntime rt(make_config());
    ASSERT_TRUE(rt.call_string("env",
        "function onChat() end\n"
        "quest = { onStart = function() end }\n"));
    ASSERT_TRUE(rt.load_contract(
        "return { routes = { [1001] = 'onChat', [1002] = 'quest.onStart' } }"));
    EXPECT_TRUE(rt.call_route(1001));
    EXPECT_TRUE(rt.call_route(1002));
    const auto snap = rt.profile_snapshot();
    EXPECT_EQ(find_bucket(snap, "onChat")->calls, 1u);          // recorded under handler name
    EXPECT_EQ(find_bucket(snap, "quest.onStart")->calls, 1u);
}

TEST(ScriptState, ProfileAttrHookAndEvalBuckets) {
    ScriptRuntime rt(make_config());
    ASSERT_TRUE(rt.call_string("env", "function myHook() return nil end"));
    ASSERT_TRUE(rt.set_attr_hook("myHook"));
    std::vector<ScriptRuntime::AttrChange> changes{
        {1, 7, 0, 1}, {2, 7, 0, 2}};
    rt.run_attr_hook_window(changes, {7}, 1000000);
    std::string out;
    EXPECT_TRUE(rt.eval_debug("1 + 2", out));
    const auto snap = rt.profile_snapshot();
    EXPECT_EQ(find_bucket(snap, "myHook")->calls, 2u);       // hook recorded under its registered name
    EXPECT_EQ(find_bucket(snap, "debug_eval")->calls, 1u);
}

TEST(ScriptState, ProfileOverBudgetRecorded) {
    ScriptConfig cfg = make_config();
    cfg.instruction_budget = 50000;
    ScriptRuntime rt(cfg);
    EXPECT_FALSE(rt.call_string("spin", "while true do end"));  // budget abort
    const auto& hist = rt.over_budget_history();
    ASSERT_EQ(hist.size(), 1u);
    EXPECT_EQ(hist[0].chunk, "spin");
    EXPECT_GT(hist[0].consumed, 0u);              // instructions consumed this call
    EXPECT_EQ(hist[0].budget, 50000u);
}

TEST(ScriptState, ProfileOverBudgetRingCap) {
    ScriptConfig cfg = make_config();
    cfg.instruction_budget = 50000;
    ScriptRuntime rt(cfg);
    for (int i = 0; i < 70; ++i) {
        rt.set_tick(static_cast<std::uint64_t>(i));
        EXPECT_FALSE(rt.call_string("spin", "while true do end"));
    }
    EXPECT_EQ(rt.over_budget_history().size(), 64u);
    EXPECT_EQ(rt.over_budget_history().front().tick, 6u);  // oldest dropped
}

TEST(ScriptState, ProfileSnapshotCopyAndReset) {
    ScriptRuntime rt(make_config());
    rt.call_string("boot", "x = 1");
    auto snap = rt.profile_snapshot();
    ASSERT_EQ(snap.size(), 1u);
    rt.profile_reset();
    EXPECT_TRUE(rt.profile_snapshot().empty());
    EXPECT_EQ(snap.size(), 1u);  // snapshot is a copy; reset does not retroact
}
