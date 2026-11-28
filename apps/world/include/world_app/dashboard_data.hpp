#pragma once

// Dashboard state snapshot aggregator (DASH-1 phase 2 data-source wiring).
// Collects from each module's existing read-only state interface and renders
// the /api/state JSON:
//   process  → /proc/self/{stat,status} (Linux) + startup time
//   links    → M1LinkServer::snapshot_links() (proxies LinkManager)
//   script   → ScriptRuntime::active_modules() (collected within the owning
//              thread's beat)
//   load     → MetricRegistry::instance().snapshot() (process-wide, lock-safe)
//   fleet    → dev_fleet run-directory file face (.run/<role>.pid +
//              logs/<role>.log)
//   orders   → OrderStore (no instances in this batch's production process →
//              empty table)
//
// Thread discipline: an internal mutex guards the snapshot copy; collection
// functions are called by each data source's owning thread (the world/cell
// pre_tick or manager pump beat), while render is called by the dashboard HTTP
// pump (main loop thread) — the two sides exchange only through the lock and
// never touch business objects across threads directly.

#include "apollo/net/link/link_manager.hpp"
#include "apollo/core/metrics/metric_registry.h"

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace world_app {

struct DashboardProcessInfo {
    std::string role;
    std::uint64_t started_ms = 0;
    // Fleet run directory (dev_fleet FLEET_DIR): reads the .run/<role>.pid +
    // logs/<role>.log file face. Empty = do not read (standalone form).
    std::string fleet_dir;
};

class DashboardDataCollector {
public:
    explicit DashboardDataCollector(DashboardProcessInfo info = {});

    // Collection face (called by each data source's owning thread — every beat
    // or on demand)
    void collect_links(const std::vector<apollo::net::link::LinkSnapshot>& links);
    void collect_script(const std::map<std::string, std::uint64_t>& modules);
    void collect_metrics(const std::vector<apollo::core::metrics::MetricRegistry::Sample>& samples);
    void collect_fleet(const std::vector<apollo::net::link::LinkSnapshot>& links);

    // Render face (called by the dashboard HTTP pump thread) — returns the
    // /api/state JSON text
    std::string render() const;

private:
    struct Data {
        std::vector<apollo::net::link::LinkSnapshot> links;
        std::map<std::string, std::uint64_t> script_modules;
        std::vector<apollo::core::metrics::MetricRegistry::Sample> metrics;
    };

    DashboardProcessInfo info_;
    mutable std::mutex mutex_;
    Data data_;
};

}  // namespace world_app
