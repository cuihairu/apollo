#pragma once
//
// Crash capture initialization (crash-capture design batch 2; docs/zh/design/crash-capture.md §2).
//
// Role: process-level crash capture face — minidumps written to disk (Crashpad
// out-of-process handler). Initialization point = the earliest part of each app's
// main() (before server.start()); the capture face must be in place first, since
// a crash can happen in any later stage (logging/config/server initialization).
//
// Three semantic rules:
//   1. The helper scans argv itself (--crash-* arguments), leaving the app's
//      argument loop untouched;
//   2. Failed initialization degrades without blocking (returns false + warn,
//      the process still starts) — a capture-face fault must not become a
//      service-face fault (fail-open);
//   3. No vcpkg/crashpad environment at compile time -> no-op stub
//      (APOLLO_HAS_CRASHPAD=0); all three trees stay green (the capture face is
//      an enhancement, not a dependency).
//
// Off by default, with a no-egress discipline: a handler with no URL configured
// runs in local mode, leaving reports in Pending without sending them out (same
// family as the logging three prohibitions / net-abstraction §5.10 outbound whitelist).

#include <string>

namespace apollo::runtime {

/// Initialization result (for app-side logging/assertions; failure is non-blocking)
struct CrashCaptureStatus {
    bool enabled = false;       ///< Whether the handler started successfully
    bool compiled_in = false;   ///< Whether crashpad is compiled in (APOLLO_HAS_CRASHPAD)
    std::string database_dir;   ///< Dump database directory (valid when enabled)
    std::string handler_path;   ///< Located handler executable path
    std::size_t pending_reports = 0; ///< Pending reports left from the previous run (sweep)
};

/// Initialize crash capture.
///
/// @param argc/argv  Original app arguments (the helper scans for --crash-dump-dir /
///                   --crash-handler-path itself; all other arguments are passed
///                   through to the handler unchanged)
/// @param proc_name  Process identifier (used for the default db directory
///                   crashdumps/<proc_name>/ and for handler --annotation proc=)
/// @return Status; the process continues normally when enabled=false (fail-open)
///
/// Defaults:
///   db      = crashdumps/<proc_name>/ (relative to cwd; each process in the
///             formation is naturally isolated in its own subdirectory)
///   handler = crashpad_handler next to the executable (three-step lookup:
///             explicit -> sibling -> compile-time cached path)
CrashCaptureStatus init_crash_capture(int argc, char* const argv[], const std::string& proc_name);

/// Trigger a deliberate crash (acceptance face --crash-test switch; same precedent
/// as the smoke driver's --demo-anchors — a note to remove once its real use is
/// verified).
///
/// @param kind "null" = null-pointer dereference (acceptance chain §3 step 2);
///             unknown kind -> false
/// @return Returns false for an unknown kind; does not return for a known kind
///         (the process crashes)
bool crash_test(const std::string& kind);

} // namespace apollo::runtime
