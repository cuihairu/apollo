#pragma once

// §3.2 persistence of the current version pointer (guards against the
// broken-version crash loop): the in-memory table swap only holds while the
// process is alive - a crash before rollback would make the next restart load
// the version already judged bad. On successful rollback/swap the persistent
// current pointer (the patch-directory version manifest) is written back, and
// a restart defaults to loading "the latest known healthy version".
//
// Division of labor vs. the §3.5 bytecode cache: the cache manifest is a
// build-time artifact and read-only at runtime; this manifest is written at
// runtime and read by the control plane - both live in the patch directory but
// with opposite access directions, hence separate files.
//
// Manifest format (line-based, TAB separated; '#' comment lines):
//   <name>\t<version:016x>
// name = module name; version = current (latest known healthy) version.
//
// Write discipline: read-modify-write of the whole table + atomic replacement
// via temp-file rename (guards against a crash mid-write leaving a truncated
// manifest). On some Windows CRT builds rename does not replace an existing
// target (the second write returns non-zero) - the fallback deletes the target
// first and then renames (tmp is fully written before deletion, so no partial
// file ever appears at the target path).
// There are only two write points - successful table swap (finish_module_swap_)
// and successful rollback (rollback_module); prepare does not write (the
// version is not yet active).

#include <cstdint>
#include <string>
#include <vector>

namespace apollo::script {

struct VersionEntry {
    std::string name;
    std::uint64_t version = 0;
};

// Line parsing (format mismatch / missing field / invalid hex = false).
bool parse_version_line(const std::string& line, VersionEntry& out);

// Read the whole manifest (missing file = empty manifest - caller treats as
// cache miss; bad lines are skipped).
std::vector<VersionEntry> load_version_manifest(const std::string& path);

// Atomic write of the whole table (temp file + rename; unwritable directory =
// false, does not throw).
bool write_version_manifest(const std::string& path,
                            const std::vector<VersionEntry>& entries);

}  // namespace apollo::script
