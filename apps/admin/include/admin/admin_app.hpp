#pragma once

// AdminApp -- the metrics exporter process shell (metrics admin channel; the
// single-exporter ruling in logging.md §5.1). v1 = the serve subcommand:
// link passive "metrics" receives 931 snapshots -> MetricsHub aggregates
// (last-wins + proc_up staleness criterion) -> HTTP /metrics serves the
// Prometheus text.
//
// The alert notifier is a separate surface (alert_notifier.hpp, L7): it does
// not go through the hub -- called directly at the 931 intake point; the
// webhook egress surface has shipped (alert_webhook.hpp); admin exposing its
// own metrics in reverse (not done in v1).

#include <cstdint>

namespace apollo::admin {

class AdminApp {
public:
    int run(int argc, char* argv[]);
};

}  // namespace apollo::admin
