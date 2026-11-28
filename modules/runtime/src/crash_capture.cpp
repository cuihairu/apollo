#include "apollo/runtime/crash_capture.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>

#include "apollo/core/log/log_manager.hpp"
#include "apollo/core/metrics/metric_registry.h"

#if APOLLO_HAS_CRASHPAD
#include <client/crash_report_database.h>
#include <client/crashpad_client.h>
#include <client/settings.h>
#endif

namespace apollo::runtime {
namespace {

// Log/metric interlock (design §2.5): init lines go to cat=crash. The helper runs
// before logging-system initialization — the log face uses write (LogManager is
// lazily safe), and the stderr backstop always emits one line (still visible when
// the log system is unavailable).
void log_crash_line(apollo::core::log::LogLevel lv, const std::string& msg) {
    apollo::core::log::global_log_manager().write(lv, "crash", msg);
    std::fprintf(stderr, "[crash] %s %s\n",
                 apollo::core::log::toString(lv), msg.c_str());
}

// Self-scan --crash-* arguments (the app's argument loop stays untouched)
struct CrashArgs {
    std::string dump_dir;    // --crash-dump-dir override
    std::string handler_path; // --crash-handler-path override
};

CrashArgs scan_args(int argc, char* const argv[]) {
    CrashArgs args;
    for (int i = 1; i < argc; i++) {
        const std::string arg = argv[i];
        if (arg == "--crash-dump-dir" && i + 1 < argc) {
            args.dump_dir = argv[++i];
        } else if (arg == "--crash-handler-path" && i + 1 < argc) {
            args.handler_path = argv[++i];
        }
    }
    return args;
}

#if APOLLO_HAS_CRASHPAD

// Executable directory (Linux: /proc/self/exe; used for sibling handler lookup)
std::filesystem::path exe_dir() {
    std::error_code ec;
    const auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec) {
        return {};
    }
    return self.parent_path();
}

// Three-step handler lookup (design §2.2): (1) explicit --crash-handler-path;
// (2) crashpad_handler next to the executable (guaranteed by POST_BUILD copy —
// the artifact ships it); (3) the compile-time find_file cached path
// (APOLLO_CRASHPAD_HANDLER_DEFAULT).
std::string locate_handler(const std::string& explicit_path) {
    if (!explicit_path.empty() && std::filesystem::exists(explicit_path)) {
        return explicit_path;
    }
    const auto dir = exe_dir();
    if (!dir.empty()) {
        const auto sibling = dir / "crashpad_handler";
        if (std::filesystem::exists(sibling)) {
            return sibling.string();
        }
    }
#if defined(APOLLO_CRASHPAD_HANDLER_DEFAULT)
    const std::string cached = APOLLO_CRASHPAD_HANDLER_DEFAULT;
    if (!cached.empty() && std::filesystem::exists(cached)) {
        return cached;
    }
#endif
    return {};
}

#endif // APOLLO_HAS_CRASHPAD

} // namespace

CrashCaptureStatus init_crash_capture(int argc, char* const argv[], const std::string& proc_name) {
    CrashCaptureStatus status;
#if !APOLLO_HAS_CRASHPAD
    (void)argc;
    (void)argv;
    (void)proc_name;
    // No-op stub: no crashpad environment (non-vcpkg configure); the process still
    // starts with the capture face absent.
    status.compiled_in = false;
    log_crash_line(apollo::core::log::LogLevel::Info, "crash capture not compiled in (no crashpad)");
    return status;
#else
    status.compiled_in = true;
    const CrashArgs args = scan_args(argc, argv);

    // db directory: crashdumps/<proc>/ (relative to cwd; child processes launched by
    // machined roster inherit cwd, so each process in the formation is naturally
    // isolated in its own subdirectory)
    const std::string db_dir =
        args.dump_dir.empty() ? "crashdumps/" + proc_name : args.dump_dir;
    std::error_code fs_ec;
    std::filesystem::create_directories(db_dir, fs_ec);

    // Pending sweep at startup (design §2.5): CrashReportDatabase is opened read-only
    // to query the Pending count — a crash is an after-the-fact event, and the live
    // process's observation face is the visible legacy of the previous run. The
    // sweep runs before StartHandler (the handler holds the database exclusively while
    // running; read once and exit before starting it).
    {
        auto db = crashpad::CrashReportDatabase::Initialize(base::FilePath(db_dir));
        if (db) {
            std::vector<crashpad::CrashReportDatabase::Report> pending;
            if (db->GetPendingReports(&pending) ==
                crashpad::CrashReportDatabase::kNoError) {
                status.pending_reports = pending.size();
                if (!pending.empty()) {
                    apollo::core::metrics::MetricRegistry::instance()
                        .counter("crash_reports_pending")
                        .increment(static_cast<std::uint64_t>(pending.size()));
                    log_crash_line(apollo::core::log::LogLevel::Info, "crash pending=" + std::to_string(pending.size()) +
                                               " db=" + db_dir);
                }
            }
        }
        // The db object is released immediately — the database handle is handed
        // back for the handler process to hold exclusively
    }

    const std::string handler = locate_handler(args.handler_path);
    if (handler.empty()) {
        // All three steps missed -> fail-open: capture off, service continues
        log_crash_line(apollo::core::log::LogLevel::Error, "crash handler not found (capture disabled, service continues)");
        return status;
    }

    crashpad::CrashpadClient client;
    // Empty URL = local mode: reports stay Pending without egress (upload off by
    // default, per the no-egress discipline).
    const bool started = client.StartHandler(
        base::FilePath(handler), base::FilePath(db_dir), base::FilePath(""),
        /*url=*/"", /*annotations=*/{{"proc", proc_name}},
        /*arguments=*/{}, /*restartable=*/false, /*asynchronous_start=*/false);
    if (!started) {
        log_crash_line(apollo::core::log::LogLevel::Error, "crash handler start failed (capture disabled, service continues)");
        return status;
    }

    status.enabled = true;
    status.database_dir = db_dir;
    status.handler_path = handler;
    log_crash_line(apollo::core::log::LogLevel::Info, "crash capture enabled db=" + db_dir + " handler=" + handler +
                               " upload=off");
    return status;
#endif
}

bool crash_test(const std::string& kind) {
    if (kind != "null") {
        return false;
    }
    log_crash_line(apollo::core::log::LogLevel::Info, "crash-test null requested: dereferencing null (acceptance hook)");
    // Null-pointer dereference — the capture face's acceptance sample (volatile
    // prevents the optimizer from eliding the dereference)
    volatile int* p = nullptr;
    *p = 1;
    return true; // Unreachable (the process has crashed); a compiler's-eye epilogue
}

} // namespace apollo::runtime
