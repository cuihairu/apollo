#pragma once

// Metrics push client (P3-3 batch: the send face of the metrics admin
// channel — the source end of the uplink pipeline under the logging.md §5.1
// three prohibitions, paired with logpush (the L4 log face)).
//
// Semantic division of labor (compare log_push_client.hpp): logs = event
// stream → kReliable + bounded queue with exactly-once re-delivery; metrics =
// sampled stream → kDroppable + no queue — each snapshot is self-contained,
// so backpressure/disconnect drops the current beat and the next beat's fresh
// snapshot naturally catches up (newest wins, never re-sent). Periodic push
// (default 5s); the provider injects a rendering closure (default =
// MetricRegistry::instance() snapshot rendering). Collection never constitutes
// a runtime dependency: pushing does not block, does not throw, and gives no
// business feedback.
//
// Threading discipline: the provider is called once per beat by the internal
// pump thread (MetricRegistry holds its own lock, so snapshotting requires no
// caller synchronization); all link traffic/reconnects happen on the pump
// thread (single writer). Link face = InterServerLink active endpoint →
// admin exporter (apps/admin serve).
//
// Windows: the link TCP base is not part of this batch (POSIX only) — degrades
// to a stub (start returns true, no push face), no #if at call sites.

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "apollo/core/metrics/metric_registry.h"

#if !defined(_WIN32)
#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_table.hpp"
#include <thread>
#endif

namespace apollo::net::metricspush {

struct MetricsPushClientConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 9106;    // admin metrics link listen port
    std::string route_json;       // Contract route JSON path (empty = start fails visibly)
    std::string self_name;        // This process's component name (handshake identity shares the proc key source)
    std::uint32_t push_interval_ms = 5000;  // Periodic push of the sampled stream (drops never backlog)
    std::uint32_t pump_interval_ms = 50;
};

// Rendering closure: pulls the current snapshot's exposition text once per
// beat (proc label already embedded — rendered at the source, so the exporter
// concatenates with zero parsing). An empty return = no samples this beat
// (an empty-body frame is still sent, keeping the proc_up liveness face).
using SnapshotProvider = std::function<std::string()>;

class MetricsPushClient {
public:
    explicit MetricsPushClient(MetricsPushClientConfig config,
                               SnapshotProvider provider);
    ~MetricsPushClient();

    MetricsPushClient(const MetricsPushClient&) = delete;
    MetricsPushClient& operator=(const MetricsPushClient&) = delete;

    // Assembly (missing route table / bad path = false, degrading to no push face, no throw)
    bool start();
    void stop();

    // Observation face
    bool connected() const;
    std::uint64_t pushed() const;   // Snapshot frames accepted by the link
    std::uint64_t dropped() const;  // Not accepted (backpressure/disconnect/encode-failure drops)

private:
    void run();

    MetricsPushClientConfig config_;
    SnapshotProvider provider_;
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> pushed_{0};
    std::atomic<std::uint64_t> dropped_{0};

#if !defined(_WIN32)
    std::uint64_t last_push_ms_ = 0;  // Pump-thread private (advances even on dropped beats, never backlogged)
    std::unique_ptr<link::RouteTable> route_table_;
    std::unique_ptr<link::LinkManager> manager_;
    std::thread pump_thread_;
#endif
};

// MetricRegistry snapshot → Prometheus exposition text (hand-assembled, no
// prometheus-cpp dependency; logging.md §5.1). counter/gauge take two lines
// per sample: `# TYPE <name> counter|gauge` +
// `<name>{proc="<proc>",<labels...>} <value>`; a histogram sample expands to a
// family: `# TYPE <name> histogram` + `<name>_bucket{le="..."} cumulative`
// (including the +Inf tail bucket) + `<name>_sum` + `<name>_count`. The TYPE
// line is emitted only once for adjacent same-name samples (the snapshot's
// stable sort keeps same-name samples adjacent). Label values escape \ " \n.
std::string render_exposition(
    const std::vector<apollo::core::metrics::MetricRegistry::Sample>& samples,
    const std::string& proc);

} // namespace apollo::net::metricspush
