// §3.2 current version pointer persistence tests (scripting-lua.md §3.2:
// rollback must persist the current version pointer -- prevents a bad-version
// crash loop).
//
// Coverage:
//   - manifest line parsing / whole-table atomic write / missing-file and
//     bad-line tolerance (store function side)
//   - writeback to disk on successful swap / commit / rollback (runtime
//     integration side)
//   - empty path = disabled (no disk write, empty table read)
//   - prepare does not write (version not yet active)
//   - crash-loop prevention: rollback -> process restart (new runtime, same
//     path) -> current pointer still the rolled-back version (the version
//     judged bad is no longer loaded by default)
//   - cross-runtime persistence: A writes, B reads

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "apollo/script/lua_bytecode_cache.hpp"
#include "apollo/script/module_version_store.hpp"
#include "apollo/script/script_runtime.hpp"

using namespace apollo::script;

namespace {

// Test working directory (private to each test, cleaned on exit). Temp dir
// path is platform-dependent.
class VersionStore : public ::testing::Test {
  protected:
    void SetUp() override {
        dir_ = std::filesystem::temp_directory_path() / "apollo_vs_store_test";
        std::filesystem::remove_all(dir_);
        std::filesystem::create_directories(dir_);
        path_ = (dir_ / "current_versions").string();
    }
    void TearDown() override {
        std::filesystem::remove_all(dir_);
    }
    std::filesystem::path dir_;
    std::string path_;
};

ScriptConfig store_config(const std::string& path) {
    ScriptConfig cfg;
    cfg.instruction_budget = 100000;
    cfg.memory_limit_bytes = 1 << 20;
    cfg.version_store_path = path;
    return cfg;
}

constexpr const char* kBody = R"(
return {
    add = function(a, b) return a + b end,
    smoke = function() return true end,
}
)";

}  // namespace

// ── store function side ───────────────────────────────────

TEST_F(VersionStore,ParseWriteLoadRoundTrip) {
    const std::vector<VersionEntry> in = {{"math", 1}, {"physics", 7}, {"net", 42}};
    ASSERT_TRUE(write_version_manifest(path_, in));
    const auto out = load_version_manifest(path_);
    ASSERT_EQ(out.size(), in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        EXPECT_EQ(out[i].name, in[i].name);
        EXPECT_EQ(out[i].version, in[i].version);
    }
}

TEST_F(VersionStore,LoadMissingReturnsEmpty) {
    EXPECT_TRUE(load_version_manifest("/nonexistent/path/nowhere").empty());
}

TEST_F(VersionStore,LoadSkipsBadLines) {
    // Comment lines / blank lines / missing fields / bad hex / trailing fields
    // are all skipped; good lines are kept.
    std::ofstream out(path_, std::ios::binary);
    out << "# comment\n"
        << "\n"
        << "math\t" << to_hex(5) << "\n"
        << "physics\n"
        << "bad\tZZZZZZZZZZZZZZZZ\n"
        << "net\t1\textra\n"
        << "logic\t" << to_hex(9) << "\n";
    out.close();
    const auto entries = load_version_manifest(path_);
    ASSERT_EQ(entries.size(), 2u);
    EXPECT_EQ(entries[0].name, "math");
    EXPECT_EQ(entries[0].version, 5u);
    EXPECT_EQ(entries[1].name, "logic");
    EXPECT_EQ(entries[1].version, 9u);
}

TEST_F(VersionStore,ParseLineRejectsMalformed) {
    VersionEntry e;
    EXPECT_FALSE(parse_version_line("", e));
    EXPECT_FALSE(parse_version_line("# comment", e));
    EXPECT_FALSE(parse_version_line("math", e));
    EXPECT_FALSE(parse_version_line("math\t1", e));
    EXPECT_FALSE(parse_version_line("math\tZZZZZZZZZZZZZZZZ", e));
    EXPECT_FALSE(parse_version_line("math\t" + to_hex(1) + "\textra", e));
    EXPECT_FALSE(parse_version_line("\t" + to_hex(1), e));
}

TEST_F(VersionStore,WriteAtomicNoTmpLeftover) {
    ASSERT_TRUE(write_version_manifest(path_, {{"a", 1}}));
    EXPECT_FALSE(std::filesystem::exists(path_ + ".tmp"));
    // Second write overwrites, still no temp-file leftover.
    ASSERT_TRUE(write_version_manifest(path_, {{"a", 2}}));
    EXPECT_FALSE(std::filesystem::exists(path_ + ".tmp"));
    const auto entries = load_version_manifest(path_);
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].version, 2u);
}

// ── runtime integration side ──────────────────────────────

TEST_F(VersionStore, PersistOnSwap) {
    ScriptRuntime rt(store_config(path_));
    ASSERT_TRUE(rt.swap_module({"math", 1, {}}, kBody));
    auto m = rt.current_version_manifest();
    ASSERT_EQ(m.size(), 1u);
    EXPECT_EQ(m["math"], 1u);
}

TEST_F(VersionStore, PersistOnCommit) {
    ScriptRuntime rt(store_config(path_));
    ASSERT_TRUE(rt.commit_module(rt.prepare_module({"math", 3, {}}, kBody)));
    auto m = rt.current_version_manifest();
    ASSERT_EQ(m.size(), 1u);
    EXPECT_EQ(m["math"], 3u);
}

TEST_F(VersionStore, PersistOnRollback) {
    ScriptRuntime rt(store_config(path_));
    ASSERT_TRUE(rt.swap_module({"math", 1, {}}, kBody));
    ASSERT_TRUE(rt.swap_module({"math", 2, {}}, kBody));
    auto before = rt.current_version_manifest();
    EXPECT_EQ(before["math"], 2u);
    ASSERT_TRUE(rt.rollback_module("math"));
    auto after = rt.current_version_manifest();
    ASSERT_EQ(after.size(), 1u);
    EXPECT_EQ(after["math"], 1u);  // rollback set current back to the previous version
}

TEST_F(VersionStore, PersistUpdatesExistingEntry) {
    ScriptRuntime rt(store_config(path_));
    ASSERT_TRUE(rt.swap_module({"math", 1, {}}, kBody));
    ASSERT_TRUE(rt.swap_module({"net", 4, {}}, kBody));
    auto m1 = rt.current_version_manifest();
    EXPECT_EQ(m1.size(), 2u);
    ASSERT_TRUE(rt.swap_module({"math", 2, {}}, kBody));
    auto m2 = rt.current_version_manifest();
    EXPECT_EQ(m2.size(), 2u);  // both modules coexist, not a single-module file
    EXPECT_EQ(m2["math"], 2u);
    EXPECT_EQ(m2["net"], 4u);
}

TEST_F(VersionStore, DisabledWhenPathEmpty) {
    ScriptConfig cfg;
    cfg.instruction_budget = 100000;
    cfg.memory_limit_bytes = 1 << 20;
    ScriptRuntime rt(cfg);  // version_store_path defaults to empty
    ASSERT_TRUE(rt.swap_module({"math", 1, {}}, kBody));
    EXPECT_TRUE(rt.current_version_manifest().empty());
    EXPECT_FALSE(std::filesystem::exists(path_));  // no disk write
}

TEST_F(VersionStore, PrepareDoesNotPersist) {
    ScriptRuntime rt(store_config(path_));
    rt.prepare_module({"math", 1, {}}, kBody);
    EXPECT_TRUE(rt.current_version_manifest().empty());
    EXPECT_FALSE(std::filesystem::exists(path_));  // prepare does not write (not activated)
}

TEST_F(VersionStore, PersistOnRejectedSwapNoWrite) {
    ScriptRuntime rt(store_config(path_));
    EXPECT_FALSE(rt.swap_module({"math", 1, {}}, "return { = );\n"));
    EXPECT_TRUE(rt.current_version_manifest().empty());
    EXPECT_FALSE(std::filesystem::exists(path_));
}

// ── crash-loop prevention (core scenario) ─────────────────

TEST_F(VersionStore, CrashLoopPrevention) {
    // Version 1 healthy -> loaded; version 2 judged bad -> rollback -> process
    // crash (scope exit).
    {
        ScriptRuntime rt1(store_config(path_));
        ASSERT_TRUE(rt1.swap_module({"math", 1, {}}, kBody));
        ASSERT_TRUE(rt1.swap_module({"math", 2, {}}, kBody));
        EXPECT_EQ(rt1.current_version_manifest()["math"], 2u);
        ASSERT_TRUE(rt1.rollback_module("math"));  // roll back to version 1
        EXPECT_EQ(rt1.current_version_manifest()["math"], 1u);
    }  // rt1 destructor = simulated process crash

    // Restart: a new runtime reads the manifest at the same path -> current = 1
    // (healthy version), not 2 (judged bad).
    ScriptRuntime rt2(store_config(path_));
    auto m = rt2.current_version_manifest();
    ASSERT_EQ(m.size(), 1u);
    EXPECT_EQ(m["math"], 1u);
}

TEST_F(VersionStore, PersistSurvivesRuntimeRestart) {
    // A writes -> A destructs -> B reads (in-process equivalent of
    // cross-process persistence).
    {
        ScriptRuntime rt_a(store_config(path_));
        ASSERT_TRUE(rt_a.swap_module({"math", 5, {}}, kBody));
    }  // rt_a destructor

    ScriptRuntime rt_b(store_config(path_));
    auto m = rt_b.current_version_manifest();
    ASSERT_EQ(m.size(), 1u);
    EXPECT_EQ(m["math"], 5u);
}

TEST_F(VersionStore, ManifestReadByFreshRuntimeWithNoWrite) {
    // Preseeded manifest (as if written by the control plane or a previous
    // run) is directly readable by a fresh runtime.
    ASSERT_TRUE(write_version_manifest(path_, {{"math", 8}, {"net", 3}}));
    ScriptRuntime rt(store_config(path_));
    auto m = rt.current_version_manifest();
    ASSERT_EQ(m.size(), 2u);
    EXPECT_EQ(m["math"], 8u);
    EXPECT_EQ(m["net"], 3u);
}
