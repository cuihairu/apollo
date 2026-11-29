// Lua property sync prototype tests (dispatch APOLLO-LUASYNC-001):
// pure-Lua BigWorld-style property sync module driven through the repo's
// ScriptRuntime host (Lua 5.5.1, vcpkg-locked). The module and its test
// scripts live under modules/script/lua/property_sync/ (four-tree same
// source: absolute paths via CMAKE_SOURCE_DIR, same discipline as
// script_tests / contract_handlers).
//
// Bridge mechanics: the module chunk is wrapped as
//   property_sync = (function() <module source> end)()
// so the chunk's `return PS` becomes the global the test scripts read.
// Test scripts fail fast via error(); ScriptRuntime's fault sink surfaces
// the Lua message into the gtest failure text. The sink is installed per
// TEST (capturing that test's frame) — installing it inside a helper that
// returns early would leave a dangling capture.
#include "apollo/script/script_runtime.hpp"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>

#include <gtest/gtest.h>

namespace {

#ifndef APOLLO_LUA_PROPERTY_SYNC_DIR
#error "APOLLO_LUA_PROPERTY_SYNC_DIR not defined"
#endif

std::string read_whole_file(const std::string& path) {
    std::ifstream in{path, std::ios::binary};
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

apollo::script::ScriptConfig suite_config() {
    apollo::script::ScriptConfig cfg;
    cfg.instruction_budget = 0;          // unlimited: 19 cases incl. churn
    cfg.memory_limit_bytes = 32u << 20;
    return cfg;
}

apollo::script::ScriptConfig stress_config() {
    apollo::script::ScriptConfig cfg;
    cfg.instruction_budget = 0;          // unlimited: 100x5x100 writes
    cfg.memory_limit_bytes = 64u << 20;  // replicas for 100 entities x 5 obs
    return cfg;
}

apollo::script::ScriptConfig smoke_config() {
    return {};  // production defaults: load-only smoke must fit the budget
}

void install_sink(apollo::script::ScriptRuntime& rt, std::string* fault) {
    rt.set_fault_sink([fault](const apollo::script::ScriptFaultEvent& e) {
        *fault = e.message;
    });
}

// Load the module into a global the test scripts can read. Returns false
// with `fault` set on any Lua-side failure. The fault sink must already be
// installed against a frame that outlives every call on `rt`.
bool load_module(apollo::script::ScriptRuntime& rt, std::string* fault) {
    const std::string source =
        read_whole_file(APOLLO_LUA_PROPERTY_SYNC_DIR "/property_sync.lua");
    if (source.empty()) {
        *fault = "property_sync.lua missing or unreadable";
        return false;
    }
    // Wrap as a function call so the module's `return PS` lands in the
    // global instead of being discarded by call_string.
    const std::string wrapped =
        "property_sync = (function()\n" + source + "\nend)()";
    return rt.call_string("property_sync", wrapped);
}

bool run_chunk(apollo::script::ScriptRuntime& rt, const char* file,
               const char* chunk_name, std::string* fault) {
    const std::string source =
        read_whole_file(std::string(APOLLO_LUA_PROPERTY_SYNC_DIR) + "/" + file);
    if (source.empty()) {
        *fault = std::string(file) + " missing or unreadable";
        return false;
    }
    return rt.call_string(chunk_name, source);
}

}  // namespace

// Module loads and exposes its face within the default production budget.
TEST(LuaPropertySync, ModuleLoadsUnderProductionBudget) {
    apollo::script::ScriptRuntime rt(smoke_config());
    std::string fault;
    install_sink(rt, &fault);
    ASSERT_TRUE(load_module(rt, &fault)) << fault;
    ASSERT_TRUE(rt.call_string("smoke",
                               "assert(type(property_sync) == 'table'); "
                               "assert(type(property_sync.define_schema) "
                               "== 'function'); "
                               "assert(type(property_sync.new_sync) "
                               "== 'function'); "
                               "assert(type(property_sync.new_entity) "
                               "== 'function'); "
                               "assert(type(property_sync."
                               "authoritative_view) == 'function')"))
        << fault;
}

// Full case matrix (>= 12 cases) runs green in one suite pass.
TEST(LuaPropertySync, SuiteCasesAllPass) {
    apollo::script::ScriptRuntime rt(suite_config());
    std::string fault;
    install_sink(rt, &fault);
    ASSERT_TRUE(load_module(rt, &fault)) << fault;
    ASSERT_TRUE(run_chunk(rt, "property_sync_tests.lua", "property_sync_tests",
                          &fault))
        << fault;
}

// Consistency stress: 100 entities x 5 observers x 100 ticks, every replica
// field-equal to the projected authoritative view; persistence journal sane.
TEST(LuaPropertySync, StressConsistency100Entities5Observers100Ticks) {
    apollo::script::ScriptRuntime rt(stress_config());
    std::string fault;
    install_sink(rt, &fault);
    ASSERT_TRUE(load_module(rt, &fault)) << fault;
    const auto t0 = std::chrono::steady_clock::now();
    ASSERT_TRUE(
        run_chunk(rt, "property_sync_stress.lua", "property_sync_stress", &fault))
        << fault;
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    // Scope matches the C++ stress timing (setup + 100 ticks + 8-tick drain
    // + verification); the Lua side additionally includes the chunk parse.
    std::printf(
        "lua_property_sync_stress: timing %lld us total (%lld us / tick "
        "over 108 ticks)\n",
        static_cast<long long>(us),
        static_cast<long long>(us / 108));
}
