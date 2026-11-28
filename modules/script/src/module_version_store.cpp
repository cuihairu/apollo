// §3.2 current version pointer persistence — manifest line parsing + atomic
// whole-table write. Format is in the same family as the §3.5 bytecode cache
// manifest (line-based TAB-separated, '#' comments, bad lines skipped), but the
// access faces are reversed: the runtime writes this manifest, the control plane
// reads it.

#include "apollo/script/module_version_store.hpp"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "apollo/script/lua_bytecode_cache.hpp"  // to_hex (reused from the same namespace)

namespace apollo::script {
namespace {

// Version field = 16 hex digits (same width as the §3.5 hash, same contract as
// to_hex).
bool parse_version_hex(const std::string& s, std::uint64_t& out) {
    if (s.size() != 16) {
        return false;
    }
    std::uint64_t v = 0;
    for (const char c : s) {
        v <<= 4;
        if (c >= '0' && c <= '9') {
            v |= static_cast<std::uint64_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            v |= static_cast<std::uint64_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            v |= static_cast<std::uint64_t>(c - 'A' + 10);
        } else {
            return false;
        }
    }
    out = v;
    return true;
}

// Overwriting an existing target via rename returns non-zero on some Windows
// CRTs (no replacement); delete the target first, then rename. The delete only
// happens after tmp has been fully written — the target path never holds a
// partial file, and the old manifest stays intact until rename succeeds.
bool place_atomic_(const std::string& tmp, const std::string& path) {
    if (std::rename(tmp.c_str(), path.c_str()) == 0) {
        return true;  // target did not exist, or the CRT supports replacement
    }
    (void)std::remove(path.c_str());
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

}  // namespace

bool parse_version_line(const std::string& line, VersionEntry& out) {
    if (line.empty() || line[0] == '#') {
        return false;
    }
    std::vector<std::string> f;
    std::stringstream ss(line);
    std::string field;
    while (std::getline(ss, field, '\t')) {
        f.push_back(field);
    }
    if (f.size() != 2 || f[0].empty()) {
        return false;
    }
    VersionEntry e;
    e.name = f[0];
    if (!parse_version_hex(f[1], e.version)) {
        return false;
    }
    out = std::move(e);
    return true;
}

std::vector<VersionEntry> load_version_manifest(const std::string& path) {
    std::vector<VersionEntry> entries;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return entries;  // missing = empty manifest (cache-miss face)
    }
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        VersionEntry e;
        if (parse_version_line(line, e)) {
            entries.push_back(std::move(e));
        }
        // Bad lines are skipped (runtime writes, control plane reads — a single
        // damaged line does not reject the whole load)
    }
    return entries;
}

bool write_version_manifest(const std::string& path,
                            const std::vector<VersionEntry>& entries) {
    // Atomic whole-table write: write a temp file first, then rename over the
    // target — a crash mid-write must not leave a truncated manifest (a partial
    // manifest would make a restart misread the current pointer, exactly the
    // crash loop this mechanism prevents).
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            return false;
        }
        out << "# apollo current module versions (written by ScriptRuntime)\n";
        for (const auto& e : entries) {
            out << e.name << '\t' << to_hex(e.version) << '\n';
        }
        out.flush();
        if (!out) {
            return false;
        }
    }
    return place_atomic_(tmp, path);
}

}  // namespace apollo::script
