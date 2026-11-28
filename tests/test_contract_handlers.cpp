// §3.4 host-boot load: handler-face sync gate (first slice of the gameplay Lua batch):
// the shipped handler placeholder module (apps/world/scripts/contract_handlers.lua) must
// satisfy the route-completeness gate of the golden contract (sdks/cpp/generated/contract.lua) --
// if apollo_gen adds a reflected message and the handler face does not keep up, this turns red immediately.
// Load-gate semantics: see ScriptRuntime::load_contract (resolves routes to handlers one by one).
#include "apollo/script/script_runtime.hpp"

#include <fstream>
#include <sstream>
#include <string>

#include <gtest/gtest.h>

namespace {

apollo::script::ScriptConfig make_config() {
    apollo::script::ScriptConfig cfg;
    cfg.instruction_budget = 100000;
    cfg.memory_limit_bytes = 1 << 20;
    return cfg;
}

std::string read_whole_file(const char* path) {
    std::ifstream in{path, std::ios::binary};
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

}  // namespace

// In-repo golden (one absolute path, four trees share the same source -- the generated-artifact discipline of script_tests).
#ifndef APOLLO_WORLD_APP_CONTRACT_HANDLERS_LUA
#error "APOLLO_WORLD_APP_CONTRACT_HANDLERS_LUA not defined"
#endif
#ifndef APOLLO_GENERATED_CONTRACT_LUA
#error "APOLLO_GENERATED_CONTRACT_LUA not defined"
#endif

TEST(ContractHandlers, ShippedHandlersSatisfyGeneratedContract) {
    const std::string handlers = read_whole_file(APOLLO_WORLD_APP_CONTRACT_HANDLERS_LUA);
    ASSERT_FALSE(handlers.empty()) << "shipped handler module missing";
    const std::string contract = read_whole_file(APOLLO_GENERATED_CONTRACT_LUA);
    ASSERT_FALSE(contract.empty()) << "golden contract.lua missing";

    apollo::script::ScriptRuntime rt(make_config());
    std::string last_fault;
    rt.set_fault_sink([&](const apollo::script::ScriptFaultEvent& e) {
        last_fault = e.message;  // The gate names the missing handler when refusing a load (diagnostic face)
    });
    ASSERT_TRUE(rt.call_string("contract_handlers", handlers))
        << (last_fault.empty() ? "" : last_fault);
    EXPECT_TRUE(rt.load_contract(contract))
        << (last_fault.empty() ? "" : last_fault);
}

TEST(ContractHandlers, ContractDataFaceExposedAfterBootLoad) {
    const std::string handlers = read_whole_file(APOLLO_WORLD_APP_CONTRACT_HANDLERS_LUA);
    const std::string contract = read_whole_file(APOLLO_GENERATED_CONTRACT_LUA);
    ASSERT_FALSE(handlers.empty());
    ASSERT_FALSE(contract.empty());

    apollo::script::ScriptRuntime rt(make_config());
    ASSERT_TRUE(rt.call_string("contract_handlers", handlers));
    ASSERT_TRUE(rt.load_contract(contract));
    // Data face: nonzero version + non-empty routes (§3.4 consumer-face entry).
    EXPECT_GT(rt.contract_version(), 0u);
    EXPECT_FALSE(rt.contract_routes().empty());
}

// D26 first slice (code-only update, sample-level acceptance): a purely internal change to the handler
// face (global names / routing face untouched) -> load gate green and contract face fully equal to the
// baseline (version + routes entry by entry) -- sample evidence that "code-only updates keep numbering,
// fields, and wire"; counter-test: a wire-breaking update (a handler global missing) is refused red by
// the load gate and the fault names it; numbering/route drift must not slip through the gate silently.
TEST(ContractHandlers, CodeOnlyPatchKeepsContractWireFace) {
    const std::string handlers = read_whole_file(APOLLO_WORLD_APP_CONTRACT_HANDLERS_LUA);
    const std::string contract = read_whole_file(APOLLO_GENERATED_CONTRACT_LUA);
    ASSERT_FALSE(handlers.empty());
    ASSERT_FALSE(contract.empty());

    apollo::script::ScriptRuntime rt_base(make_config());
    ASSERT_TRUE(rt_base.call_string("contract_handlers", handlers));
    ASSERT_TRUE(rt_base.load_contract(contract));
    const auto base_version = rt_base.contract_version();
    const auto base_routes = rt_base.contract_routes();
    ASSERT_FALSE(base_routes.empty());

    // Code-only update sample: rewrite the first handler's body (local state + equivalent no-op), global
    // name and signature unchanged -- minimal form of editing handler internals without changing the routing face.
    const std::string needle = "session_up = function() end";
    const std::size_t at = handlers.find(needle);
    ASSERT_NE(at, std::string::npos) << "shipped placeholder line not found";
    const std::string patched = handlers.substr(0, at)
        + "session_up = function() local _kept = true; _kept = not _kept end"
        + handlers.substr(at + needle.size());
    ASSERT_NE(patched, handlers);

    apollo::script::ScriptRuntime rt_new(make_config());
    std::string last_fault;
    rt_new.set_fault_sink([&](const apollo::script::ScriptFaultEvent& e) {
        last_fault = e.message;
    });
    ASSERT_TRUE(rt_new.call_string("contract_handlers", patched))
        << (last_fault.empty() ? "" : last_fault);
    ASSERT_TRUE(rt_new.load_contract(contract))
        << (last_fault.empty() ? "" : last_fault);

    // Wire face fully equal: contract version and number-to-handler mapping identical entry by entry (numbering/fields unchanged).
    EXPECT_EQ(base_version, rt_new.contract_version());
    EXPECT_EQ(base_routes, rt_new.contract_routes());
}

TEST(ContractHandlers, WireBreakingHandlerUpdateRejectedByLoadGate) {
    const std::string handlers = read_whole_file(APOLLO_WORLD_APP_CONTRACT_HANDLERS_LUA);
    const std::string contract = read_whole_file(APOLLO_GENERATED_CONTRACT_LUA);
    ASSERT_FALSE(handlers.empty());
    ASSERT_FALSE(contract.empty());

    // Counter-baseline: the shipped file passes the gate.
    apollo::script::ScriptRuntime rt_ok(make_config());
    ASSERT_TRUE(rt_ok.call_string("contract_handlers", handlers));
    ASSERT_TRUE(rt_ok.load_contract(contract));

    // Wire-breaking update sample: the last handler line is missing (bare route name resolves to nothing) -> gate red.
    const std::string needle = "space_position_projection = function() end\n";
    const std::size_t at = handlers.find(needle);
    ASSERT_NE(at, std::string::npos) << "shipped placeholder line not found";
    const std::string broken = handlers.substr(0, at) + handlers.substr(at + needle.size());
    ASSERT_NE(broken, handlers);

    apollo::script::ScriptRuntime rt_bad(make_config());
    std::string last_fault;
    rt_bad.set_fault_sink([&](const apollo::script::ScriptFaultEvent& e) {
        last_fault = e.message;
    });
    ASSERT_TRUE(rt_bad.call_string("contract_handlers", broken));
    EXPECT_FALSE(rt_bad.load_contract(contract)) << "wire-breaking update must not load";
    EXPECT_NE(last_fault.find("route handler missing: space_position_projection"),
              std::string::npos)
        << (last_fault.empty() ? "(no fault)" : last_fault);
    // Refusal discipline: the old data face stays untouched after the gate goes red (red on first load = empty face, version/routes remain zero).
    EXPECT_EQ(rt_bad.contract_version(), 0u);
    EXPECT_TRUE(rt_bad.contract_routes().empty());
}
