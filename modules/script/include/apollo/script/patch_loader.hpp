#pragma once

// §3.2 Phase A engineering surface: patch directory read + hash verification
// (prerequisite for control-plane loading).
//
// The patch directory is produced by the build pipeline (§3.5) with this shape:
//   <name>.lua      source (required - prepare input and hash target)
//   <name>.luac     precompiled bytecode (optional - shipped only when the
//                   version header matches)
//   manifest       triple manifest (same format as §3.5 lua_bytecode_cache:
//                  <name>\t<src_hash:016x>\t<bc_hash:016x>\t<format_sig>)
//
// Verification discipline (the control plane goes through this layer before
// calling prepare):
//   - source hash mismatch = tampering/corruption -> reject the module
//     (record in errors, do not throw);
//   - bytecode hash mismatch = artifact corruption -> drop bytecode, keep
//     source (artifact fallback still usable);
//   - format_sig mismatch = different Lua patch version (§3.5 version-header
//     discipline) -> drop bytecode, keep source;
//   - missing source = reject. Missing manifest / unreadable directory = overall
//     error.
//
// Division of labor: this surface only does "read + verify + ship artifacts";
// compile/smoke/table swap belong to ScriptRuntime::prepare_module
// (Phase A mainline). The control plane calls prepare/commit serially based on
// the manifest returned here (including dependency topological order, which is
// orchestrated by the control plane).

#include <cstdint>
#include <string>
#include <vector>

namespace apollo::script {

struct PatchModule {
    std::string name;
    std::string source;                   // verified source (prepare input)
    std::vector<std::uint8_t> bytecode;   // may be empty (no artifact / hash or header mismatch)
    std::uint64_t source_hash = 0;        // source hash recorded in manifest (verified equal)
    std::uint64_t bytecode_hash = 0;      // bytecode hash recorded in manifest
};

struct PatchLoadResult {
    std::vector<PatchModule> modules;  // modules that passed verification (manifest order)
    std::vector<std::string> errors;   // "<name>: <reason>" lines (rejected / overall errors)
};

// Read the patch directory (entry-by-entry verification driven by manifest).
// Missing directory / missing manifest / bad manifest lines are skipped - bad
// entries do not reject the whole load (same discipline as §3.5 manifest
// surface).
PatchLoadResult load_patch_directory(const std::string& dir);

}  // namespace apollo::script
