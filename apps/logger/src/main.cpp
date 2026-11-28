// logger -- entry point of the log collection process shell (ADR-013 charter /
// logger-app.md §6 batch L3).
//
// v1 shape = read-only aggregation CLI (scan for retrieval / follow for tailing);
// the process can join a fleet (dev_fleet roster entry, no ports -- the three
// prohibitions). The push exit is left as a seam without an implementation
// (logger/push_sink.hpp; swap in InterServerLink after collector face M1).

#include "apollo/runtime/crash_capture.hpp"
#include "apollo/core/log/log_manager.h"
#include "apollo/net/metricspush/metrics_push_env.hpp"
#include "logger/logger_app.hpp"

int main(int argc, char* argv[]) {
    // stdout is the query result face -- logger itself configures no log output
    // (the ring is memory-only); lazy default initialization would install a
    // console appender and pollute stdout, so initialize explicitly first.
    // Crash capture works as usual (dumps land in crashdumps/, human-visible
    // lines go straight to stderr).
    auto& logs = apollo::core::log::global_log_manager();
    apollo::core::log::LogManagerConfig config;
    config.consoleEnabled = false;
    config.fileEnabled = false;
    logs.initialize(config);

    // L4 metrics push exit (logging.md §5.1): liveness-only (an empty snapshot
    // keeps the proc_up liveness face; this process has no business metrics)
    auto metrics_push = apollo::net::metricspush::make_metrics_push_from_env("logger");
    (void)metrics_push;

    apollo::runtime::init_crash_capture(argc, argv, "logger");
    return logger::LoggerApp().run(argc, argv);
}
