// Lua bytecode cache tests (scripting-lua.md §3.5).
//
// Coverage:
//   - manifest line parsing (valid / bad hex / missing fields / comment lines)
//   - cache hit ("b" load + cache_hits count)
//   - three invalidation-rule fallbacks: source hash change / format signature change / artifact corruption
//   - artifact passes the hash gate but "b" load fails -> backstop fallback to source
//   - manifest missing / no entry in manifest -> fallback (counted as miss)
//   - env unset: zero counters on the cache face (stats reflect only the cache face itself)
//   - load_contract goes through the cache (intersection of §3.4 x §3.5)
//
// The test produces its own .luac + manifest (luaL_loadbufferx + lua_dump, same path as the
// lua_precompile tool); each case has its own cache directory, everything is written in binary mode
// (Windows text-mode CRLF pitfall), and all handles are closed before remove_all.

#include <lua.hpp>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "apollo/script/lua_bytecode_cache.hpp"
#include "apollo/script/script_runtime.hpp"

using namespace apollo::script;

namespace {

namespace fs = std::filesystem;

void set_env(const char* name, const char* value) {
#ifdef _WIN32
    ::_putenv_s(name, value);
#else
    ::setenv(name, value, 1);
#endif
}

void unset_env(const char* name) {
#ifdef _WIN32
    ::_putenv_s(name, "");
#else
    ::unsetenv(name);
#endif
}

fs::path make_cache_dir(const std::string& tag) {
    fs::path dir = fs::temp_directory_path() / ("apollo_bc_tests_" + tag);
    fs::create_directories(dir);
    return dir;
}

void write_bytes(const fs::path& path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(static_cast<bool>(out));
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    ASSERT_TRUE(static_cast<bool>(out));
}

void write_manifest(const fs::path& dir, const std::string& text) {
    std::vector<std::uint8_t> bytes(text.begin(), text.end());
    ASSERT_NO_FATAL_FAILURE(write_bytes(dir / "manifest", bytes));
}

// Self-produced artifact via the same path as the lua_precompile tool: compile source -> dump.
std::vector<std::uint8_t> compile_chunk(const char* name, const std::string& src) {
    lua_State* L = luaL_newstate();
    EXPECT_NE(L, nullptr);
    EXPECT_EQ(luaL_loadbufferx(L, src.data(), src.size(), name, "t"), LUA_OK);
    std::vector<std::uint8_t> bytes;
    lua_dump(L, [](lua_State*, const void* p, std::size_t sz, void* ud) -> int {
        auto* out = static_cast<std::vector<std::uint8_t>*>(ud);
        const auto* b = static_cast<const std::uint8_t*>(p);
        out->insert(out->end(), b, b + sz);
        return 0;
    }, &bytes, 0);
    lua_close(L);
    return bytes;
}

// Valid manifest entry line (all three fields correct -> hit face).
std::string manifest_line(const char* name, const std::string& src,
                          const std::vector<std::uint8_t>& bc) {
    std::string line = std::string(name) + '\t';
    line += to_hex(fnv1a64(reinterpret_cast<const std::uint8_t*>(src.data()),
                           src.size()));
    line += '\t';
    line += to_hex(fnv1a64(bc.data(), bc.size()));
    line += '\t';
    line += bytecode_format_signature();
    return line;
}

void cleanup_dir(const fs::path& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);  // Call after all handles are closed (Windows handle-lifetime pitfall)
}

ScriptConfig make_config() {
    ScriptConfig cfg;
    cfg.instruction_budget = 100000;
    cfg.memory_limit_bytes = 1 << 20;
    return cfg;
}

}  // namespace

// ---- manifest decoding face ----

TEST(BytecodeCache, ParseManifestLine) {
    ManifestEntry e;
    EXPECT_TRUE(parse_manifest_line("boot\t0123456789abcdef\tfedcba9876543210\t55/4/8/8/8", e));
    EXPECT_EQ(e.name, "boot");
    EXPECT_EQ(e.source_hash, 0x0123456789abcdefULL);
    EXPECT_EQ(e.bytecode_hash, 0xfedcba9876543210ULL);
    EXPECT_EQ(e.format_sig, "55/4/8/8/8");

    EXPECT_FALSE(parse_manifest_line("boot\tzzzz\t0123456789abcdef\tsig", e));   // Bad hex
    EXPECT_FALSE(parse_manifest_line("boot\t0123456789abcdef\tsig", e));         // 3 fields
    EXPECT_FALSE(parse_manifest_line("\t0123456789abcdef\t0123456789abcdef\tsig", e)); // Empty name
    EXPECT_FALSE(parse_manifest_line("boot\t0123456789abcdef\t0123456789abcdef\t", e)); // Empty sig
    EXPECT_FALSE(parse_manifest_line("# comment", e));                            // Comment line

    EXPECT_EQ(to_hex(0xdeadbeefULL), "00000000deadbeef");
}

// ---- hit face ----

TEST(BytecodeCache, CacheHitCountsAndRuns) {
    const std::string src = "result = (41 + 1) == 42";
    fs::path dir = make_cache_dir("hit");
    const auto bc = compile_chunk("boot", src);
    ASSERT_FALSE(bc.empty());
    ASSERT_NO_FATAL_FAILURE(write_bytes(dir / "boot.luac", bc));
    ASSERT_NO_FATAL_FAILURE(write_manifest(dir, manifest_line("boot", src, bc) + "\n"));

    set_env(kBytecodeCacheEnv, dir.string().c_str());
    {
        ScriptRuntime rt(make_config());
        EXPECT_TRUE(rt.call_string("boot", src));
        EXPECT_TRUE(rt.get_global_bool("result"));
        EXPECT_EQ(rt.stats().cache_hits, 1u);
        EXPECT_EQ(rt.stats().cache_misses, 0u);
        // Loading the same chunk again = another hit.
        EXPECT_TRUE(rt.call_string("boot", src));
        EXPECT_EQ(rt.stats().cache_hits, 2u);
    }
    unset_env(kBytecodeCacheEnv);
    cleanup_dir(dir);
}

// ---- three invalidation-rule fallbacks ----

TEST(BytecodeCache, SourceHashMismatchFallsBack) {
    const std::string src = "result = true";
    fs::path dir = make_cache_dir("srch");
    const auto bc = compile_chunk("boot", src);
    ASSERT_NO_FATAL_FAILURE(write_bytes(dir / "boot.luac", bc));
    // The manifest source hash corresponds to a different source (source changed without rerunning the pipeline).
    ASSERT_NO_FATAL_FAILURE(
        write_manifest(dir, manifest_line("boot", "result = false", bc) + "\n"));

    set_env(kBytecodeCacheEnv, dir.string().c_str());
    {
        ScriptRuntime rt(make_config());
        EXPECT_TRUE(rt.call_string("boot", src));  // Falls back to compiling source; semantics unchanged
        EXPECT_TRUE(rt.get_global_bool("result"));
        EXPECT_EQ(rt.stats().cache_hits, 0u);
        EXPECT_EQ(rt.stats().cache_misses, 1u);
    }
    unset_env(kBytecodeCacheEnv);
    cleanup_dir(dir);
}

TEST(BytecodeCache, BytecodeCorruptedFallsBack) {
    const std::string src = "result = true";
    fs::path dir = make_cache_dir("corrupt");
    const auto bc = compile_chunk("boot", src);
    ASSERT_NO_FATAL_FAILURE(write_manifest(dir, manifest_line("boot", src, bc) + "\n"));
    // Corrupted artifact (manifest hash matches, file does not -- on-disk damage/tampering).
    const std::string garbage = "\x1bLua\x55" "truncated-garbage";
    ASSERT_NO_FATAL_FAILURE(write_bytes(
        dir / "boot.luac",
        std::vector<std::uint8_t>(garbage.begin(), garbage.end())));

    set_env(kBytecodeCacheEnv, dir.string().c_str());
    {
        ScriptRuntime rt(make_config());
        EXPECT_TRUE(rt.call_string("boot", src));
        EXPECT_TRUE(rt.get_global_bool("result"));
        EXPECT_EQ(rt.stats().cache_hits, 0u);
        EXPECT_EQ(rt.stats().cache_misses, 1u);
    }
    unset_env(kBytecodeCacheEnv);
    cleanup_dir(dir);
}

TEST(BytecodeCache, FormatSignatureMismatchFallsBack) {
    const std::string src = "result = true";
    fs::path dir = make_cache_dir("fmtsig");
    const auto bc = compile_chunk("boot", src);
    ASSERT_NO_FATAL_FAILURE(write_bytes(dir / "boot.luac", bc));
    // Format signature comes from another Lua build (different version/size set).
    std::string line = manifest_line("boot", src, bc);
    line = line.substr(0, line.rfind('\t') + 1) + "999/1/2/4/8";
    ASSERT_NO_FATAL_FAILURE(write_manifest(dir, line + "\n"));

    set_env(kBytecodeCacheEnv, dir.string().c_str());
    {
        ScriptRuntime rt(make_config());
        EXPECT_TRUE(rt.call_string("boot", src));
        EXPECT_EQ(rt.stats().cache_hits, 0u);
        EXPECT_EQ(rt.stats().cache_misses, 1u);
    }
    unset_env(kBytecodeCacheEnv);
    cleanup_dir(dir);
}

// ---- miss face ----

TEST(BytecodeCache, InvalidBytecodeFallsBackAfterHash) {
    const std::string src = "result = true";
    fs::path dir = make_cache_dir("bload");
    // Hash gate is self-consistent (manifest hash = file hash), but the file is not valid bytecode --
    // "b" load fails -> backstop fallback to source (loading never fails because of the cache).
    const std::string garbage = "this is not bytecode at all";
    const std::vector<std::uint8_t> bytes(garbage.begin(), garbage.end());
    ASSERT_NO_FATAL_FAILURE(write_bytes(dir / "boot.luac", bytes));
    std::string line = std::string("boot") + '\t' +
                       to_hex(fnv1a64(reinterpret_cast<const std::uint8_t*>(src.data()),
                                      src.size())) +
                       '\t' + to_hex(fnv1a64(bytes.data(), bytes.size())) + '\t' +
                       bytecode_format_signature();
    ASSERT_NO_FATAL_FAILURE(write_manifest(dir, line + "\n"));

    set_env(kBytecodeCacheEnv, dir.string().c_str());
    {
        ScriptRuntime rt(make_config());
        EXPECT_TRUE(rt.call_string("boot", src));
        EXPECT_TRUE(rt.get_global_bool("result"));
        EXPECT_EQ(rt.stats().cache_hits, 0u);
        EXPECT_EQ(rt.stats().cache_misses, 1u);
    }
    unset_env(kBytecodeCacheEnv);
    cleanup_dir(dir);
}

TEST(BytecodeCache, ManifestMissingFallsBack) {
    fs::path dir = make_cache_dir("nomanifest");  // Directory present, manifest absent
    set_env(kBytecodeCacheEnv, dir.string().c_str());
    {
        ScriptRuntime rt(make_config());
        EXPECT_TRUE(rt.call_string("boot", "result = true"));
        EXPECT_EQ(rt.stats().cache_hits, 0u);
        EXPECT_EQ(rt.stats().cache_misses, 1u);
    }
    unset_env(kBytecodeCacheEnv);
    cleanup_dir(dir);
}

TEST(BytecodeCache, EntryMissingCountsMiss) {
    const std::string src = "result = true";
    fs::path dir = make_cache_dir("noentry");
    const auto bc = compile_chunk("other", src);
    ASSERT_NO_FATAL_FAILURE(write_bytes(dir / "other.luac", bc));
    ASSERT_NO_FATAL_FAILURE(write_manifest(dir, manifest_line("other", src, bc) + "\n"));

    set_env(kBytecodeCacheEnv, dir.string().c_str());
    {
        ScriptRuntime rt(make_config());
        EXPECT_TRUE(rt.call_string("boot", src));  // No "boot" entry in the manifest
        EXPECT_EQ(rt.stats().cache_hits, 0u);
        EXPECT_EQ(rt.stats().cache_misses, 1u);
    }
    unset_env(kBytecodeCacheEnv);
    cleanup_dir(dir);
}

TEST(BytecodeCache, EnvUnsetMeansNoCacheStats) {
    unset_env(kBytecodeCacheEnv);
    ScriptRuntime rt(make_config());
    EXPECT_TRUE(rt.call_string("boot", "result = true"));
    EXPECT_TRUE(rt.get_global_bool("result"));
    EXPECT_EQ(rt.stats().cache_hits, 0u);
    EXPECT_EQ(rt.stats().cache_misses, 0u);
}

// ---- §3.4 x §3.5 intersection: contract table loading goes through the cache ----

TEST(BytecodeCache, LoadContractUsesCache) {
    const std::string src = R"(
function h_1001() contract_hit = true end
return { routes = { [1001] = 'h_1001' }, version = 7 }
)";
    fs::path dir = make_cache_dir("contract");
    const auto bc = compile_chunk("contract", src);
    ASSERT_NO_FATAL_FAILURE(write_bytes(dir / "contract.luac", bc));
    ASSERT_NO_FATAL_FAILURE(write_manifest(dir, manifest_line("contract", src, bc) + "\n"));

    set_env(kBytecodeCacheEnv, dir.string().c_str());
    {
        ScriptRuntime rt(make_config());
        EXPECT_TRUE(rt.load_contract(src));
        EXPECT_EQ(rt.contract_version(), 7u);
        EXPECT_EQ(rt.stats().cache_hits, 1u);
        EXPECT_TRUE(rt.call_route(1001));
        EXPECT_TRUE(rt.get_global_bool("contract_hit"));
    }
    unset_env(kBytecodeCacheEnv);
    cleanup_dir(dir);
}
