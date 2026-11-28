// ScriptRuntime sandbox host tests (scripting-lua.md §2/§4/§6).
//
// Coverage:
//   - Standard library whitelist (base/string/table/math/utf8/coroutine available)
//   - Sandbox defaults (io/os/debug/dofile/loadfile/collectgarbage not visible)
//   - load accepts text only (binary chunks rejected)
//   - Instruction budget interruption (infinite loop aborted, state recoverable)
//   - Memory cap (error on exceed, no process OOM)
//   - pcall isolation (runtime errors do not crash the process, counted as faults)
//   - Named module injection (§4.1, the sole startup-time injection channel)

#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <lua.hpp>

#include "apollo/script/script_runtime.hpp"

using namespace apollo::script;

namespace {

ScriptConfig make_config() {
    ScriptConfig cfg;
    cfg.instruction_budget = 100000;  // infinite loop must exceed it
    cfg.memory_limit_bytes = 1 << 20;
    return cfg;
}

}  // namespace

// ── Whitelist libraries ──────────────────────────────────

TEST(ScriptRuntime, WhitelistLibrariesAvailable) {
    ScriptRuntime rt(make_config());
    EXPECT_TRUE(rt.call_string("t", R"(
result = type(string) == "table" and type(table) == "table"
      and type(math) == "table" and type(coroutine) == "table"
)"));
    EXPECT_TRUE(rt.get_global_bool("result"));
}

TEST(ScriptRuntime, SandboxOmitsOsIoDebug) {
    ScriptRuntime rt(make_config());
    EXPECT_TRUE(rt.call_string("t", R"(
result = os == nil and io == nil and debug == nil
      and dofile == nil and loadfile == nil and collectgarbage == nil
)"));
    EXPECT_TRUE(rt.get_global_bool("result"));
}

TEST(ScriptRuntime, LoadRejectsBytecode) {
    ScriptRuntime rt(make_config());
    // Binary chunk signature (\x1bLua) — load accepts text only (§2: every
    // byte string is treated as source; precompiled artifacts go through the
    // §3.5 cache load face with manifest triple validation, never `load`)
    const std::string chunk = std::string("\x1bLua garbage-not-real-bytecode", 28);
    EXPECT_FALSE(rt.call_string("b", chunk));
    EXPECT_EQ(rt.stats().fault_syntax, 1u);
}

// ── Instruction budget ───────────────────────────────────

TEST(ScriptRuntime, InstructionBudgetInterruptsLoop) {
    ScriptRuntime rt(make_config());
    EXPECT_FALSE(rt.call_string("loop", "while true do end"));
    EXPECT_EQ(rt.stats().fault_budget, 1u);
    // state recoverable after the interrupt (fault isolation, no process crash)
    rt.reset_budget();
    EXPECT_TRUE(rt.call_string("ok", "result = 1"));
    EXPECT_EQ(rt.get_global_string("result"), "1");
}

TEST(ScriptRuntime, BudgetRechargesPerCall) {
    ScriptRuntime rt(make_config());
    // each of the two infinite-loop calls burns its own budget independently
    EXPECT_FALSE(rt.call_string("l1", "while true do end"));
    EXPECT_FALSE(rt.call_string("l2", "while true do end"));
    EXPECT_EQ(rt.stats().fault_budget, 2u);
}

// ── Memory cap ───────────────────────────────────────────

TEST(ScriptRuntime, MemoryLimitEnforced) {
    ScriptRuntime rt(make_config());
    // one million 100-byte strings under a 1MB cap must exceed it
    EXPECT_FALSE(rt.call_string("oom",
        "local t = {} for i = 1, 1000000 do t[i] = string.rep('x', 100) end"));
    // after the cap Lua keeps retrying allocations (error message included), so the count is ≥1 rather than exactly 1
    EXPECT_GE(rt.stats().fault_memory, 1u);
    // state continues past the cap (subsequent small calls work)
    rt.reset_budget();
    EXPECT_TRUE(rt.call_string("ok", "result = 2"));
    EXPECT_EQ(rt.get_global_string("result"), "2");
}

// ── Fault isolation ──────────────────────────────────────

TEST(ScriptRuntime, PcallIsolatesRuntimeError) {
    ScriptRuntime rt(make_config());
    EXPECT_FALSE(rt.call_string("bad", "error('boom')"));
    EXPECT_EQ(rt.stats().fault_runtime, 1u);
    // state stays healthy and keeps working afterwards
    EXPECT_TRUE(rt.call_string("ok", "result = 3"));
    EXPECT_EQ(rt.get_global_string("result"), "3");
}

TEST(ScriptRuntime, FaultSinkReceivesEvents) {
    ScriptRuntime rt(make_config());
    std::vector<ScriptFaultEvent> events;
    rt.set_fault_sink([&](const ScriptFaultEvent& e) { events.push_back(e); });
    rt.call_string("mine", "error('boom')");
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].kind, ScriptFaultEvent::Kind::kRuntime);
    EXPECT_EQ(events[0].chunk, "mine");
    EXPECT_NE(events[0].message.find("boom"), std::string::npos);
}

// ── Named module injection (§4.1) ────────────────────────

namespace {

int gettag(lua_State* L) {
    lua_pushinteger(L, 42);
    return 1;
}

const luaL_Reg kTestApi[] = {
    {"gettag", gettag},
    {nullptr, nullptr},
};

}  // namespace

TEST(ScriptRuntime, RegisterModuleExposesApi) {
    ScriptRuntime rt(make_config());
    rt.register_module("testapi", kTestApi);
    EXPECT_TRUE(rt.call_string("t", "result = testapi.gettag()"));
    EXPECT_EQ(rt.get_global_string("result"), "42");
}

// ── Module hot swap (§3.2 atomicity and rollback) ────────

TEST(ScriptRuntime, SwapModuleAtomic) {
    ScriptRuntime rt(make_config());
    rt.swap_module({"quest", 41, {}}, "return { version = 41 }");
    rt.swap_module({"quest", 42, {}}, "return { version = 42 }");
    EXPECT_TRUE(rt.has_module("quest"));
    EXPECT_TRUE(rt.call_string("t", "result = quest.version"));
    EXPECT_EQ(rt.get_global_string("result"), "42");
}

TEST(ScriptRuntime, SwapModuleFailureKeepsOld) {
    ScriptRuntime rt(make_config());
    rt.swap_module({"quest", 41, {}}, "return { version = 41 }");
    EXPECT_FALSE(rt.swap_module({"quest", 42, {}}, "error('broken patch')"));
    // old table not replaced (frozen-zone semantics: compile/smoke failure never touches live references)
    EXPECT_TRUE(rt.call_string("t", "result = quest.version"));
    EXPECT_EQ(rt.get_global_string("result"), "41");
}

TEST(ScriptRuntime, SwapModuleRejectsMissingDeps) {
    ScriptRuntime rt(make_config());
    EXPECT_FALSE(rt.swap_module({"skill", 1, {"quest"}}, "return {}"));
    EXPECT_FALSE(rt.has_module("skill"));
    rt.swap_module({"quest", 1, {}}, "return { version = 1 }");
    EXPECT_TRUE(rt.swap_module({"skill", 1, {"quest"}}, "return { version = 1 }"));
}

TEST(ScriptRuntime, SwapModuleSmokeGate) {
    ScriptRuntime rt(make_config());
    EXPECT_FALSE(rt.swap_module({"m", 1, {}}, "return { smoke = function() return false end }"));
    EXPECT_FALSE(rt.has_module("m"));
    EXPECT_TRUE(rt.swap_module({"m", 2, {}}, "return { smoke = function() return true end }"));
    EXPECT_TRUE(rt.has_module("m"));
}

TEST(ScriptRuntime, SwapModuleCallsOnReload) {
    ScriptRuntime rt(make_config());
    rt.swap_module({"m", 1, {}}, "return { version = 1 }");
    rt.swap_module({"m", 2, {}}, R"(
        local t = { version = 2 }
        t.onReload = function(old)
            reloaded = (old ~= nil) and old.version or -1
        end
        return t
    )");
    rt.call_string("t", "result = reloaded");
    EXPECT_EQ(rt.get_global_string("result"), "1");
}

TEST(ScriptRuntime, RollbackRestoresFrozen) {
    ScriptRuntime rt(make_config());
    rt.swap_module({"m", 1, {}}, "return { version = 1 }");
    rt.swap_module({"m", 2, {}}, "return { version = 2 }");
    EXPECT_TRUE(rt.rollback_module("m"));
    EXPECT_TRUE(rt.call_string("t", "result = m.version"));
    EXPECT_EQ(rt.get_global_string("result"), "1");
    // rolling back again → frozen zone already empty, fails
    EXPECT_FALSE(rt.rollback_module("m"));
}

TEST(ScriptRuntime, ReloadListenerFires) {
    ScriptRuntime rt(make_config());
    std::vector<std::string> events;
    rt.set_reload_listener([&](const char* name, std::uint64_t version) {
        events.push_back(std::string(name) + ":" + std::to_string(version));
    });
    rt.swap_module({"m", 7, {}}, "return { version = 7 }");
    EXPECT_EQ(rt.active_modules().size(), 1u);
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0], "m:7");
}

// ── Attribute hook window (§5.1/§5.2) ────────────────────

namespace {
std::vector<ScriptRuntime::AttrChange> make_changes() {
    return {{100, 3, 10, 20}, {101, 3, 5, 6}, {102, 7, 1, 2}};
}
}  // namespace

TEST(ScriptRuntime, AttrHookModifiesValue) {
    ScriptRuntime rt(make_config());
    rt.call_string("hook", R"(
function onAttrChanged(entity, attr, old, new)
    return new + 1
end
)");
    ASSERT_TRUE(rt.set_attr_hook("onAttrChanged"));
    auto changes = make_changes();
    rt.run_attr_hook_window(changes, {3, 7}, 1000000);
    EXPECT_EQ(changes[0].new_value, 21);
    EXPECT_EQ(changes[1].new_value, 7);
    EXPECT_EQ(changes[2].new_value, 3);
}

TEST(ScriptRuntime, AttrHookOutOfWhitelistSkipped) {
    ScriptRuntime rt(make_config());
    rt.call_string("hook", "function onAttrChanged(e, a, o, n) return n + 100 end");
    ASSERT_TRUE(rt.set_attr_hook("onAttrChanged"));
    auto changes = make_changes();
    rt.run_attr_hook_window(changes, {7}, 1000000);  // only attr 7 is whitelisted
    EXPECT_EQ(changes[0].new_value, 20);  // out-of-whitelist value untouched
    EXPECT_EQ(changes[2].new_value, 102);
    EXPECT_GE(rt.stats().attr_hook_skipped_whitelist, 2u);
}

TEST(ScriptRuntime, AttrHookErrorKeepsOriginal) {
    ScriptRuntime rt(make_config());
    rt.call_string("hook", "function onAttrChanged(e, a, o, n) error('bad formula') end");
    ASSERT_TRUE(rt.set_attr_hook("onAttrChanged"));
    auto changes = make_changes();
    rt.run_attr_hook_window(changes, {3}, 1000000);
    EXPECT_EQ(changes[0].new_value, 20);  // error → original value
    EXPECT_EQ(changes[1].new_value, 6);
    EXPECT_EQ(rt.stats().attr_hook_faults, 2u);  // both attr 3 entries faulted
    // state can continue
    EXPECT_TRUE(rt.call_string("ok", "result = 1"));
}

TEST(ScriptRuntime, AttrHookBudgetSkipsRest) {
    ScriptRuntime rt(make_config());
    rt.call_string("hook", "function onAttrChanged(e, a, o, n) return n + 1 end");
    ASSERT_TRUE(rt.set_attr_hook("onAttrChanged"));
    auto changes = make_changes();
    rt.run_attr_hook_window(changes, {3, 7}, 0);  // budget 0 → everything skipped
    EXPECT_EQ(changes[0].new_value, 20);
    EXPECT_EQ(rt.stats().attr_hook_skipped_budget, 3u);
    // recovers next frame (§5.2)
    rt.reset_attr_frame();
    auto changes2 = make_changes();
    rt.run_attr_hook_window(changes2, {3, 7}, 1000000);
    EXPECT_EQ(changes2[0].new_value, 21);
}

TEST(ScriptRuntime, AttrHookNilReturnsOriginal) {
    ScriptRuntime rt(make_config());
    rt.call_string("hook", "function onAttrChanged(e, a, o, n) return nil end");
    ASSERT_TRUE(rt.set_attr_hook("onAttrChanged"));
    auto changes = make_changes();
    rt.run_attr_hook_window(changes, {3}, 1000000);
    EXPECT_EQ(changes[0].new_value, 20);  // nil return = no modification
}

TEST(ScriptRuntime, AttrHookAbsentFunctionSafe) {
    ScriptRuntime rt(make_config());
    EXPECT_FALSE(rt.set_attr_hook("no_such_fn"));
    auto changes = make_changes();
    rt.run_attr_hook_window(changes, {3, 7}, 1000000);  // no hook → empty window
    EXPECT_EQ(changes[0].new_value, 20);
    EXPECT_EQ(rt.stats().attr_hook_calls, 0u);
}

// ── Module circuit breaker (§6.1) ────────────────────────

namespace {
ScriptConfig breaker_config() {
    ScriptConfig cfg = make_config();
    cfg.breaker_window_ticks = 1000;      // W
    cfg.breaker_fault_limit = 3;          // M
    cfg.breaker_quarantine_ticks = 600;   // Q
    return cfg;
}

const char* kBreakerModule = R"(
local t = { version = 1 }
t.boom = function() error('handler fault') end
t.ok = function() worked = true end
return t
)";
}  // namespace

TEST(ScriptRuntime, BreakerTripsAfterThreeFaults) {
    ScriptRuntime rt(breaker_config());
    rt.swap_module({"m", 1, {}}, kBreakerModule);
    EXPECT_FALSE(rt.call_module("m", "boom"));
    EXPECT_FALSE(rt.call_module("m", "boom"));
    EXPECT_FALSE(rt.call_module("m", "boom"));
    EXPECT_TRUE(rt.is_quarantined("m"));
    EXPECT_EQ(rt.quarantine_remaining("m"), 600u);
    // short-circuit during quarantine: never enters Lua (handler side effects do not happen)
    EXPECT_FALSE(rt.call_module("m", "ok"));
    EXPECT_FALSE(rt.get_global_bool("worked"));
    EXPECT_EQ(rt.stats().circuit_rejects, 1u);
}

TEST(ScriptRuntime, BreakerWindowSlides) {
    ScriptRuntime rt(breaker_config());
    rt.swap_module({"m", 1, {}}, kBreakerModule);
    rt.call_module("m", "boom");
    rt.call_module("m", "boom");
    rt.set_tick(1001);  // window slid past: tick 0 FAULT expired (0+W ≤ 1001)
    rt.call_module("m", "boom");  // 3rd overall, but only 1 inside the window
    EXPECT_FALSE(rt.is_quarantined("m"));
}

TEST(ScriptRuntime, BreakerHalfOpenRecovers) {
    ScriptRuntime rt(breaker_config());
    rt.swap_module({"m", 1, {}}, kBreakerModule);
    for (int i = 0; i < 3; ++i) {
        rt.call_module("m", "boom");
    }
    ASSERT_TRUE(rt.is_quarantined("m"));
    rt.set_tick(600);  // quarantine expired
    EXPECT_FALSE(rt.is_quarantined("m"));
    EXPECT_TRUE(rt.call_module("m", "ok"));  // half-open lets one probe through, and it succeeds
    EXPECT_TRUE(rt.get_global_bool("worked"));
    EXPECT_FALSE(rt.is_quarantined("m"));    // breaker account cleared
}

TEST(ScriptRuntime, BreakerHalfOpenFaultDoublesQuarantine) {
    ScriptRuntime rt(breaker_config());
    rt.swap_module({"m", 1, {}}, kBreakerModule);
    for (int i = 0; i < 3; ++i) {
        rt.call_module("m", "boom");  // trip → until 600
    }
    rt.set_tick(600);
    rt.call_module("m", "boom");  // half-open probe faults again → span doubles
    EXPECT_TRUE(rt.is_quarantined("m"));
    EXPECT_EQ(rt.quarantine_remaining("m"), 1200u);
}

TEST(ScriptRuntime, BreakerHotSwapClears) {
    ScriptRuntime rt(breaker_config());
    rt.swap_module({"m", 1, {}}, kBreakerModule);
    for (int i = 0; i < 3; ++i) {
        rt.call_module("m", "boom");
    }
    ASSERT_TRUE(rt.is_quarantined("m"));
    EXPECT_TRUE(rt.swap_module({"m", 2, {}},
                               "return { version = 2, ok = function() return true end }"));
    EXPECT_FALSE(rt.is_quarantined("m"));    // hot swap clears it automatically
    EXPECT_TRUE(rt.call_module("m", "ok"));  // new version usable right away
}

TEST(ScriptRuntime, BreakerConfigurableLimit) {
    ScriptConfig cfg = breaker_config();
    cfg.breaker_fault_limit = 1;  // M=1: a single FAULT trips the breaker
    ScriptRuntime rt(cfg);
    rt.swap_module({"m", 1, {}}, kBreakerModule);
    EXPECT_FALSE(rt.call_module("m", "boom"));
    EXPECT_TRUE(rt.is_quarantined("m"));
}

TEST(ScriptRuntime, CallModuleDispatches) {
    ScriptRuntime rt(breaker_config());
    rt.swap_module({"m", 1, {}}, "return { greet = function() greeted = 'hi' end }");
    EXPECT_TRUE(rt.call_module("m", "greet"));
    EXPECT_EQ(rt.get_global_string("greeted"), "hi");
}

TEST(ScriptRuntime, CallModuleMissingHandlerFaults) {
    ScriptRuntime rt(breaker_config());
    rt.swap_module({"m", 1, {}}, "return { version = 1 }");
    EXPECT_FALSE(rt.call_module("m", "nope"));
    EXPECT_EQ(rt.stats().fault_runtime, 1u);
}

// ── Contract table loading (§3.4) ────────────────────────

namespace {
// Handler face the contract depends on: global onChat + quest.onStart.
const char* kContractEnv = R"(
function onChat() routed_chat = true end
quest = { onStart = function() routed_start = true end }
)";
}  // namespace

TEST(ScriptRuntime, LoadContractStoresDataFace) {
    ScriptRuntime rt(make_config());
    ASSERT_TRUE(rt.call_string("env", kContractEnv));
    EXPECT_TRUE(rt.load_contract(R"(
return {
    version = 3,
    routes = { [1001] = 'onChat', [1002] = 'quest.onStart' },
    write_whitelist = { 3, 7 },
}
)"));
    EXPECT_EQ(rt.contract_version(), 3u);
    const auto routes = rt.contract_routes();
    ASSERT_EQ(routes.size(), 2u);
    EXPECT_EQ(routes.at(1001), "onChat");
    EXPECT_EQ(routes.at(1002), "quest.onStart");
    EXPECT_EQ(rt.contract_write_whitelist(), (std::vector<std::uint64_t>{3, 7}));
}

TEST(ScriptRuntime, LoadContractRejectsMissingHandler) {
    ScriptRuntime rt(make_config());
    ASSERT_TRUE(rt.call_string("env", kContractEnv));
    // handler present in the bin but missing in Lua → consistency gate rejects the swap (sdk-contract §10.6)
    EXPECT_FALSE(rt.load_contract("return { routes = { [1001] = 'no_such_fn' } }"));
    EXPECT_EQ(rt.contract_version(), 0u);  // old data face untouched
    EXPECT_TRUE(rt.contract_routes().empty());
}

TEST(ScriptRuntime, LoadContractRejectsBadStructure) {
    ScriptRuntime rt(make_config());
    ASSERT_TRUE(rt.call_string("env", kContractEnv));
    EXPECT_FALSE(rt.load_contract("return 42"));                       // not a table
    EXPECT_FALSE(rt.load_contract("return { write_whitelist = {1} }")); // missing routes
    EXPECT_FALSE(rt.load_contract("return { routes = 'x' }"));          // routes not a table
    EXPECT_FALSE(rt.load_contract("error('boom')"));                    // compile/execution error
}

TEST(ScriptRuntime, LoadContractAtomicKeepsOldOnReject) {
    ScriptRuntime rt(make_config());
    ASSERT_TRUE(rt.call_string("env", kContractEnv));
    ASSERT_TRUE(rt.load_contract(
        "return { version = 1, routes = { [1001] = 'onChat' }, write_whitelist = { 3 } }"));
    EXPECT_FALSE(rt.load_contract("return { version = 2, routes = { [1001] = 'ghost' } }"));
    EXPECT_EQ(rt.contract_version(), 1u);
    ASSERT_EQ(rt.contract_routes().count(1001), 1u);
    EXPECT_EQ(rt.contract_routes().at(1001), "onChat");
    EXPECT_EQ(rt.contract_write_whitelist(), (std::vector<std::uint64_t>{3}));
}

TEST(ScriptRuntime, CallRouteDispatches) {
    ScriptRuntime rt(make_config());
    ASSERT_TRUE(rt.call_string("env", kContractEnv));
    ASSERT_TRUE(rt.load_contract(
        "return { version = 1, routes = { [1001] = 'onChat', [1002] = 'quest.onStart' } }"));
    EXPECT_TRUE(rt.call_route(1001));
    EXPECT_TRUE(rt.get_global_bool("routed_chat"));
    EXPECT_TRUE(rt.call_route(1002));
    EXPECT_TRUE(rt.get_global_bool("routed_start"));
    EXPECT_FALSE(rt.call_route(9999));  // unregistered id
}

TEST(ScriptRuntime, ContractWhitelistFeedsAttrHook) {
    ScriptRuntime rt(make_config());
    ASSERT_TRUE(rt.call_string("env", kContractEnv));
    ASSERT_TRUE(rt.load_contract(
        "return { version = 1, routes = {}, write_whitelist = { 3 } }"));
    rt.call_string("hook", "function onAttrChanged(e, a, o, n) return n + 1 end");
    ASSERT_TRUE(rt.set_attr_hook("onAttrChanged"));
    auto changes = make_changes();  // attrs 3,3,7
    rt.run_attr_hook_window(changes, rt.contract_write_whitelist(), 1000000);
    EXPECT_EQ(changes[0].new_value, 21);  // whitelisted: modified
    EXPECT_EQ(changes[2].new_value, 2);   // outside the whitelist (7 ∉ {3}): original value
}

// ── Generator artifact load face (§3.4 + sdk-contract §10.6) ──
// contract.lua is emitted in the same batch by apollo_gen (golden checked
// in); the shape the loader consumes is anchored by this group of
// integration tests — changing the contract/writer and forgetting the
// shape goes red.

namespace {
std::string read_generated_contract_lua() {
    std::ifstream in{APOLLO_GENERATED_CONTRACT_LUA, std::ios::binary};
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}
}  // namespace

TEST(ScriptRuntime, GeneratedContractLuaLoads) {
    const std::string src = read_generated_contract_lua();
    ASSERT_FALSE(src.empty());  // artifact committed with the repo (golden discipline)
    ScriptRuntime rt(make_config());
    // Probe: wrap the artifact in a function, run it to get M back, and
    // validate the shape before loading — routes must be a flat table,
    // write_whitelist all integers (attr ids), version a number. The golden
    // file is a content anchor, not a semantic anchor (re-emitting after a
    // writer change and committing stays green), so semantic anchors are
    // re-asserted here: routes and the reflect entries of M.msgs align both
    // ways (static precondition of the sdk-contract §10.6 load-time gate),
    // whitelist ids exist, and predict includes client_predicted
    // (sdk-contract §5). Handler face: an empty function registered per
    // routes entry (the load gate only checks existence; the real handler
    // face ships with the gameplay Lua batch).
    ASSERT_TRUE(rt.call_string("probe",
        "local M = (function()\n" + src + "\nend)()\n"
        "assert(type(M.routes) == 'table', 'routes must be a table')\n"
        "assert(type(M.version) == 'number', 'version must be a number')\n"
        "assert(type(M.write_whitelist) == 'table', 'whitelist must be a table')\n"
        "local ids, wl, stubs = {}, {}, {}\n"
        "for id, h in pairs(M.routes) do\n"
        "    local m = M.msgs[id]\n"
        "    assert(m and m.binding == 'reflect', 'route must map to a reflect message')\n"
        "    assert(m.name == h, 'route handler must be the message name')\n"
        "    ids[#ids + 1] = id\n"
        "end\n"
        "for id, m in pairs(M.msgs) do\n"
        "    if m.binding == 'reflect' then assert(M.routes[id], 'reflect message must have a route') end\n"
        "end\n"
        "table.sort(ids)\n"
        "for _, v in ipairs(M.write_whitelist) do\n"
        "    assert(type(v) == 'number', 'whitelist entries must be attr ids')\n"
        "    local a = M.attrs[v]\n"
        "    assert(a, 'whitelist id must exist in attrs')\n"
        "    local hit = false\n"
        "    for _, p in ipairs(a.predict) do\n"
        "        if p == 'client_predicted' then hit = true end\n"
        "    end\n"
        "    assert(hit, 'whitelist attr must be client_predicted')\n"
        "    wl[#wl + 1] = v\n"
        "end\n"
        "for _, h in pairs(M.routes) do stubs[#stubs + 1] = 'function ' .. h .. '() end' end\n"
        "table.sort(stubs)\n"
        "__probe_n = tostring(#ids)\n"
        "__probe_first = tostring(ids[1] or '')\n"
        "__probe_version = tostring(M.version)\n"
        "__probe_wl = table.concat(wl, ',')\n"
        "__probe_stubs = table.concat(stubs, '\\n')\n"));
    // The current contract has ≥1 reflect business message (routes must be non-empty before load-face semantics come into play).
    const std::string stubs = rt.get_global_string("__probe_stubs");
    ASSERT_FALSE(stubs.empty());
    ASSERT_TRUE(rt.call_string("stubs", stubs));
    // Full load path: the gate passes per entry → data face (routes/version/whitelist ids) matches the probe values.
    ASSERT_TRUE(rt.load_contract(src));
    const auto routes = rt.contract_routes();
    EXPECT_EQ(routes.size(),
              static_cast<size_t>(std::stoul(rt.get_global_string("__probe_n"))));
    EXPECT_EQ(rt.contract_version(),
              std::stoull(rt.get_global_string("__probe_version")));
    std::vector<std::uint64_t> wl;
    if (const std::string s = rt.get_global_string("__probe_wl"); !s.empty()) {
        std::istringstream ss{s};
        for (std::string tok; std::getline(ss, tok, ','); ) {
            wl.push_back(std::stoull(tok));
        }
    }
    EXPECT_EQ(rt.contract_write_whitelist(), wl);
    EXPECT_TRUE(rt.call_route(static_cast<std::uint32_t>(
        std::stoul(rt.get_global_string("__probe_first")))));
}

TEST(ScriptRuntime, GeneratedContractGateRejectsMissingHandler) {
    // Loading the artifact with no handler face in place → the consistency
    // gate rejects the load (handler in the bin but missing in Lua,
    // sdk-contract §10.6) — generator artifacts are not a free pass.
    const std::string src = read_generated_contract_lua();
    ASSERT_FALSE(src.empty());
    ScriptRuntime rt(make_config());
    std::vector<ScriptFaultEvent> events;
    rt.set_fault_sink([&](const ScriptFaultEvent& e) { events.push_back(e); });
    EXPECT_FALSE(rt.load_contract(src));
    ASSERT_EQ(events.size(), 1u);
    EXPECT_NE(events[0].message.find("route handler missing:"), std::string::npos);
    EXPECT_EQ(rt.stats().fault_runtime, 1u);
}

// ── §6.1 event face: WARN debounce + TRIP/RECOVER + structured fields ──

namespace {
// Budget 12000: a single hook beat (10k step) is already ≥80% (9600); two
// beats (20k) must exceed. An empty for loop costs ≥1 VM instruction per
// iteration → 12000 iterations land exactly in the one-beat range [10k, 20k).
ScriptConfig warn_config() {
    ScriptConfig cfg = make_config();
    cfg.instruction_budget = 12000;
    return cfg;
}
}  // namespace

TEST(ScriptRuntime, WarnFiresAt80PercentBudget) {
    ScriptRuntime rt(warn_config());
    std::vector<ScriptFaultEvent> events;
    rt.set_fault_sink([&](const ScriptFaultEvent& e) { events.push_back(e); });
    rt.swap_module({"m", 1, {}},
                   "return { spin = function() for i = 1, 12000 do end end }");
    EXPECT_TRUE(rt.call_module("m", "spin"));  // executes successfully (under the cap)
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].kind, ScriptFaultEvent::Kind::kWarnBudget);
    EXPECT_EQ(events[0].consumed, 10000u);
    EXPECT_EQ(events[0].budget, 12000u);
    EXPECT_EQ(rt.stats().budget_warns, 1u);
    EXPECT_EQ(rt.stats().faults, 0u);  // WARN does not count as a fault
}

TEST(ScriptRuntime, WarnDebouncedWithin256Ticks) {
    ScriptRuntime rt(warn_config());
    std::vector<ScriptFaultEvent> events;
    rt.set_fault_sink([&](const ScriptFaultEvent& e) { events.push_back(e); });
    rt.swap_module({"m", 1, {}},
                   "return { spin = function() for i = 1, 12000 do end end }");
    rt.call_module("m", "spin");
    rt.call_module("m", "spin");
    EXPECT_EQ(events.size(), 1u);  // debounced for the same (module,handler) within 256 ticks
    rt.set_tick(256);
    rt.call_module("m", "spin");
    EXPECT_EQ(events.size(), 2u);
}

TEST(ScriptRuntime, WarnUnderThresholdSilent) {
    ScriptRuntime rt(warn_config());
    std::vector<ScriptFaultEvent> events;
    rt.set_fault_sink([&](const ScriptFaultEvent& e) { events.push_back(e); });
    rt.swap_module({"m", 1, {}}, "return { tiny = function() return 1 end }");
    EXPECT_TRUE(rt.call_module("m", "tiny"));
    EXPECT_TRUE(events.empty());
    EXPECT_EQ(rt.stats().budget_warns, 0u);
}

TEST(ScriptRuntime, TripAndRecoverEventsFire) {
    ScriptRuntime rt(breaker_config());
    std::vector<ScriptFaultEvent> events;
    rt.set_fault_sink([&](const ScriptFaultEvent& e) { events.push_back(e); });
    rt.swap_module({"m", 1, {}}, kBreakerModule);
    for (int i = 0; i < 3; ++i) {
        rt.call_module("m", "boom");
    }
    // 3 FAULT + 1 TRIP
    ASSERT_EQ(events.size(), 4u);
    EXPECT_EQ(events[3].kind, ScriptFaultEvent::Kind::kCircuitTripped);
    rt.set_tick(600);
    EXPECT_TRUE(rt.call_module("m", "ok"));  // half-open probe succeeds
    ASSERT_EQ(events.size(), 5u);
    EXPECT_EQ(events[4].kind, ScriptFaultEvent::Kind::kCircuitRecovered);
}

TEST(ScriptRuntime, HotSwapClearsEmitsRecover) {
    ScriptRuntime rt(breaker_config());
    std::vector<ScriptFaultEvent> events;
    rt.set_fault_sink([&](const ScriptFaultEvent& e) { events.push_back(e); });
    rt.swap_module({"m", 1, {}}, kBreakerModule);
    for (int i = 0; i < 3; ++i) {
        rt.call_module("m", "boom");
    }
    rt.swap_module({"m", 2, {}}, "return { version = 2 }");
    ASSERT_GE(events.size(), 4u);
    EXPECT_EQ(events.back().kind, ScriptFaultEvent::Kind::kCircuitRecovered);
}

TEST(ScriptRuntime, FaultEventCarriesStructuredFields) {
    ScriptRuntime rt(make_config());
    std::vector<ScriptFaultEvent> events;
    rt.set_fault_sink([&](const ScriptFaultEvent& e) { events.push_back(e); });
    rt.set_tick(42);
    rt.call_string("bad", "error('boom')");
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].tick, 42u);
    EXPECT_EQ(events[0].budget, 100000u);
    EXPECT_GT(events[0].ts_wall_ms, 0u);
}

// ── §7.1 attach eval (sandboxed execution at tick boundary; admin channel face belongs to the host batch) ──

TEST(ScriptRuntime, EvalDebugReturnsExpression) {
    ScriptRuntime rt(make_config());
    std::string out;
    EXPECT_TRUE(rt.eval_debug("1 + 2", out));
    EXPECT_EQ(out, "3");
    EXPECT_TRUE(rt.eval_debug("'w' .. 'orld'", out));
    EXPECT_EQ(out, "world");
}

TEST(ScriptRuntime, EvalDebugExecutesStatement) {
    ScriptRuntime rt(make_config());
    std::string out;
    EXPECT_TRUE(rt.eval_debug("dbg = 7", out));
    EXPECT_TRUE(out.empty());  // statement path yields no return value
    EXPECT_EQ(rt.get_global_string("dbg"), "7");
}

TEST(ScriptRuntime, EvalDebugFaultIsolated) {
    ScriptRuntime rt(make_config());
    std::string out;
    EXPECT_FALSE(rt.eval_debug("error('nope')", out));
    EXPECT_EQ(rt.stats().fault_runtime, 1u);
    // failure face: result = the error text verbatim (consumed by the receipt face; includes the Lua error text)
    EXPECT_NE(out.find("nope"), std::string::npos);
    // state can continue
    EXPECT_TRUE(rt.eval_debug("2 * 2", out));
    EXPECT_EQ(out, "4");
}

TEST(ScriptRuntime, EvalDebugBudgetGoverned) {
    ScriptRuntime rt(make_config());
    std::string out;
    EXPECT_FALSE(rt.eval_debug("while true do end", out));  // budget governs eval
    EXPECT_EQ(rt.stats().fault_budget, 1u);
    EXPECT_TRUE(rt.eval_debug("1", out));
}

TEST(ScriptRuntime, EvalDebugResultCapped) {
    ScriptRuntime rt(make_config());
    std::string out;
    EXPECT_TRUE(rt.eval_debug("string.rep('x', 100000)", out));
    EXPECT_EQ(out.size(), 4096u);  // result size cap
}

TEST(ScriptRuntime, EvalDebugRateLimitedPerTick) {
    ScriptRuntime rt(make_config());
    std::string out;
    for (int i = 0; i < 8; ++i) {
        EXPECT_TRUE(rt.eval_debug("1", out));  // default per-tick cap of 8
    }
    EXPECT_FALSE(rt.eval_debug("1", out));  // 9th call rejected
    EXPECT_EQ(out, "rate limited");  // failure face: result = the error text
    rt.set_tick(1);  // recovers on the next tick
    EXPECT_TRUE(rt.eval_debug("1", out));
}

// ── Breaker state persistence (§6.1 guards against bad-version crash loops) ──

TEST(ScriptRuntime, BreakerStateRoundtripRestoresQuarantine) {
    ScriptRuntime rt(breaker_config());
    rt.swap_module({"m", 1, {}}, kBreakerModule);
    rt.set_tick(5000);
    EXPECT_FALSE(rt.call_module("m", "boom"));
    EXPECT_FALSE(rt.call_module("m", "boom"));
    EXPECT_FALSE(rt.call_module("m", "boom"));
    EXPECT_TRUE(rt.is_quarantined("m"));

    const auto blob = rt.export_breaker_state();
    EXPECT_FALSE(blob.empty());

    ScriptRuntime rt2(breaker_config());
    rt2.set_tick(5000);
    ASSERT_TRUE(rt2.import_breaker_state(blob));
    // quarantine restored with the state: the bad module stays quarantined across restart (crash-loop protection)
    EXPECT_TRUE(rt2.is_quarantined("m"));
    EXPECT_EQ(rt2.quarantine_remaining("m"), 600u);
    EXPECT_FALSE(rt2.call_module("m", "ok"));  // short-circuited, never enters Lua
    EXPECT_FALSE(rt2.get_global_bool("worked"));
    EXPECT_EQ(rt2.stats().circuit_rejects, 1u);
}

TEST(ScriptRuntime, BreakerQuarantineSurvivesTickAdvance) {
    ScriptRuntime rt(breaker_config());
    rt.swap_module({"m", 1, {}}, kBreakerModule);
    rt.set_tick(5000);
    rt.call_module("m", "boom");
    rt.call_module("m", "boom");
    rt.call_module("m", "boom");
    const auto blob = rt.export_breaker_state();

    // restart lands on a later tick: remaining quarantine converted against absolute ticks
    ScriptRuntime rt2(breaker_config());
    rt2.set_tick(5200);
    ASSERT_TRUE(rt2.import_breaker_state(blob));
    EXPECT_TRUE(rt2.is_quarantined("m"));
    EXPECT_EQ(rt2.quarantine_remaining("m"), 400u);
}

TEST(ScriptRuntime, BreakerOnlyQuarantinedEntriesPersisted) {
    ScriptRuntime rt(breaker_config());
    rt.swap_module({"m", 1, {}}, kBreakerModule);
    rt.swap_module({"n", 1, {}}, kBreakerModule);
    rt.call_module("m", "boom");  // single fault, below M so no quarantine
    const auto blob = rt.export_breaker_state();

    ScriptRuntime rt2(breaker_config());
    ASSERT_TRUE(rt2.import_breaker_state(blob));
    EXPECT_FALSE(rt2.is_quarantined("m"));
    EXPECT_FALSE(rt2.is_quarantined("n"));
}

TEST(ScriptRuntime, WarnDebounceStampSurvivesRestart) {
    ScriptRuntime rt(warn_config());
    std::vector<ScriptFaultEvent> events;
    rt.set_fault_sink([&](const ScriptFaultEvent& e) { events.push_back(e); });
    rt.swap_module({"m", 1, {}},
                   "return { spin = function() for i = 1, 12000 do end end }");
    rt.call_module("m", "spin");  // WARN #1
    ASSERT_EQ(events.size(), 1u);

    const auto blob = rt.export_breaker_state();
    ScriptRuntime rt2(warn_config());
    std::vector<ScriptFaultEvent> events2;
    rt2.set_fault_sink([&](const ScriptFaultEvent& e) { events2.push_back(e); });
    rt2.set_tick(150);  // fewer than 256 ticks since the stamp
    ASSERT_TRUE(rt2.import_breaker_state(blob));
    rt2.swap_module({"m", 1, {}},
                    "return { spin = function() for i = 1, 12000 do end end }");
    rt2.call_module("m", "spin");
    EXPECT_TRUE(events2.empty());  // debounce window spans the restart (prevents a restart alarm storm)
    EXPECT_EQ(rt2.stats().budget_warns, 0u);
}

TEST(ScriptRuntime, BreakerImportRejectsBadBlob) {
    ScriptRuntime rt(breaker_config());
    rt.set_tick(10);
    EXPECT_FALSE(rt.import_breaker_state({}));                   // empty
    EXPECT_FALSE(rt.import_breaker_state({'A', 'P', 'L', 'B', 9}));  // unknown version
    EXPECT_FALSE(rt.import_breaker_state({'X', 'P', 'L', 'B', 1}));  // magic mismatch
    // state stays unpolluted
    EXPECT_TRUE(rt.quarantined_modules().empty());
    EXPECT_TRUE(rt.is_quarantined("m") == false);
}

// ── WARN threshold configurable (§6.1) ───────────────────

TEST(ScriptRuntime, WarnThresholdHigherSilences) {
    ScriptConfig cfg = warn_config();
    cfg.warn_threshold_percent = 90;  // spin 83% < 90%: silent
    ScriptRuntime rt(cfg);
    std::vector<ScriptFaultEvent> events;
    rt.set_fault_sink([&](const ScriptFaultEvent& e) { events.push_back(e); });
    rt.swap_module({"m", 1, {}},
                   "return { spin = function() for i = 1, 12000 do end end }");
    EXPECT_TRUE(rt.call_module("m", "spin"));
    EXPECT_TRUE(events.empty());
    EXPECT_EQ(rt.stats().budget_warns, 0u);
}

TEST(ScriptRuntime, WarnThresholdLowerFires) {
    ScriptConfig cfg = warn_config();
    cfg.warn_threshold_percent = 50;  // spin 83% ≥ 50%: fires
    ScriptRuntime rt(cfg);
    std::vector<ScriptFaultEvent> events;
    rt.set_fault_sink([&](const ScriptFaultEvent& e) { events.push_back(e); });
    rt.swap_module({"m", 1, {}},
                   "return { spin = function() for i = 1, 12000 do end end }");
    EXPECT_TRUE(rt.call_module("m", "spin"));
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].kind, ScriptFaultEvent::Kind::kWarnBudget);
    EXPECT_EQ(rt.stats().budget_warns, 1u);
}

TEST(ScriptRuntime, WarnThresholdZeroDisables) {
    ScriptConfig cfg = warn_config();
    cfg.warn_threshold_percent = 0;  // 0 = disabled
    ScriptRuntime rt(cfg);
    std::vector<ScriptFaultEvent> events;
    rt.set_fault_sink([&](const ScriptFaultEvent& e) { events.push_back(e); });
    rt.swap_module({"m", 1, {}},
                   "return { spin = function() for i = 1, 12000 do end end }");
    EXPECT_TRUE(rt.call_module("m", "spin"));
    EXPECT_TRUE(events.empty());
    EXPECT_EQ(rt.stats().budget_warns, 0u);
}
