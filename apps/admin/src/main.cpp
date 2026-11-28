// admin -- process-shell entry point for the metrics exporter (the metrics
// admin channel; the single-exporter ruling in logging.md §5.1).
//
// v1 shape = a serve subcommand: link passive "metrics" (9106) receives 931
// snapshots + HTTP(9107) serves /metrics. admin stays off the business path
// (the three prohibitions); crash capture runs as usual.

#include "apollo/core/log/log_manager.h"
#include "apollo/runtime/crash_capture.hpp"
#include "admin/admin_app.hpp"

int main(int argc, char* argv[]) {
    // stdout is the query-result surface (serve's opening line) -- admin has
    // no log sinks of its own (the ring is memory-only), and lazy default
    // initialization would install a console appender and pollute output, so
    // initialize explicitly up front.
    auto& logs = apollo::core::log::global_log_manager();
    apollo::core::log::LogManagerConfig config;
    config.consoleEnabled = false;
    config.fileEnabled = false;
    logs.initialize(config);

    apollo::runtime::init_crash_capture(argc, argv, "admin");
    return apollo::admin::AdminApp().run(argc, argv);
}
