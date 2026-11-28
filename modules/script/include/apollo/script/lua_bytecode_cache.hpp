#pragma once

// Lua bytecode cache surface (scripting-lua §3.5): a read-only load path backed by
// build-time precompiled artifacts validated against a manifest triple (source hash /
// bytecode hash / version format signature string).
//
// Division of labor: the build pipeline (the lua_precompile tool) produces
// `<name>.luac` + manifest; at runtime (ScriptRuntime) validation against the manifest
// gates the "b" branch of luaL_loadbufferx. The runtime side is read-only, never
// writes — invalidation rules (Lua version change / source change / loader logic
// change) are all handled by rerunning the pipeline at build time, and at runtime any
// of the three validations failing falls back to compiling from source (mode "t").
//
// Hard line unchanged (§2): `load` still refuses bytecode for runtime strings
// (sandbox_load mode "t"); this path only serves artifacts built by this project and
// never goes through `load`.
//
// Manifest format (line-based, TAB separated; '#' marks a comment line):
//   <name>\t<src_hash:016x>\t<bc_hash:016x>\t<format_sig>
// name = chunk name (file stem, matching the chunk name passed by the loader);
// format_sig = bytecode format signature (LUA_VERSION_RELEASE_NUM + four size fields,
// see bytecode_format_signature — an equivalent form of the version-header criterion:
// it does not depend on bytecode header layout, and tool and runtime take the same
// values from the same macro set).

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace apollo::script {

// Cache toggle env var (empty/unset = off, the load surface always compiles from
// source; non-empty = cache directory).
inline constexpr const char* kBytecodeCacheEnv = "APOLLO_LUA_BYTECODE_CACHE";

// Bytecode format signature (same macros, same values in tool and runtime; must
// differ across minor Lua versions).
std::string bytecode_format_signature();

// FNV-1a 64 (for tamper/corruption detection, not a cryptographic contract —
// collision resistance sufficient for our own build artifacts).
std::uint64_t fnv1a64(const std::uint8_t* data, std::size_t size);

struct ManifestEntry {
    std::string name;
    std::uint64_t source_hash = 0;
    std::uint64_t bytecode_hash = 0;
    std::string format_sig;
};

// Line parse (format mismatch / missing field / invalid hex = false).
bool parse_manifest_line(const std::string& line, ManifestEntry& out);

// Read the whole manifest (missing file = empty manifest — callers treat as a miss;
// bad lines are skipped).
std::vector<ManifestEntry> load_manifest(const std::string& path);

std::string to_hex(std::uint64_t v);

}  // namespace apollo::script
