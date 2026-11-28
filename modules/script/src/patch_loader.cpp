// §3.2 Phase A engineering implementation — patch directory reads + hash
// validation. Manifest-driven per entry: the source hash must pass (failure =
// reject load); a bytecode hash / format_sig failure = discard the bytecode and
// keep the source (artifact fallback still works, same version-header discipline
// as §3.5).

#include "apollo/script/patch_loader.hpp"

#include <fstream>
#include <sstream>

#include "apollo/script/lua_bytecode_cache.hpp"  // load_manifest / fnv1a64 /
                                                  // bytecode_format_signature

namespace apollo::script {
namespace {

// Byte file read (same shape as script_runtime's read_bytes_file; file-local).
bool read_bytes(const std::string& path, std::vector<std::uint8_t>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    const std::string& s = buffer.str();
    out.assign(s.begin(), s.end());
    return true;
}

bool read_text(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    out = buffer.str();
    return true;
}

}  // namespace

PatchLoadResult load_patch_directory(const std::string& dir) {
    PatchLoadResult result;
    std::vector<ManifestEntry> manifest = load_manifest(dir + "/manifest");
    if (manifest.empty()) {
        // Manifest missing or all lines bad = overall error (the control plane must
        // be aware the directory cannot be loaded).
        result.errors.push_back("manifest: missing or empty in " + dir);
        return result;
    }
    for (const auto& e : manifest) {
        PatchModule m;
        m.name = e.name;
        m.source_hash = e.source_hash;
        m.bytecode_hash = e.bytecode_hash;
        std::string source;
        if (!read_text(dir + "/" + e.name + ".lua", source)) {
            result.errors.push_back(e.name + ": source file missing");
            continue;
        }
        if (e.source_hash != fnv1a64(reinterpret_cast<const std::uint8_t*>(source.data()),
                                     source.size())) {
            result.errors.push_back(e.name + ": source hash mismatch (tampered or stale)");
            continue;
        }
        m.source = std::move(source);
        std::vector<std::uint8_t> bytes;
        if (read_bytes(dir + "/" + e.name + ".luac", bytes)) {
            // Double validation of the bytecode artifact: whole-block hash
            // (corruption) and version header (cross Lua minor versions).
            // Either mismatch = discard the bytecode and keep the source
            // (artifact fallback still works; no wholesale load rejection).
            if (e.bytecode_hash == fnv1a64(bytes.data(), bytes.size()) &&
                e.format_sig == bytecode_format_signature()) {
                m.bytecode = std::move(bytes);
            }
        }
        result.modules.push_back(std::move(m));
    }
    return result;
}

}  // namespace apollo::script
