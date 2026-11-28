#pragma once

// Metrics aggregation seam (apps/admin exporter: the single exporter of
// logging.md §5.1 -- consumes each process's MetricRegistry snapshot via 931
// uplink, aggregates it, then assembles Prometheus text itself, without
// pulling in prometheus-cpp).
//
// Semantics (a sampled stream, paired with the send side's queue-less
// kDroppable):
//   last-wins per proc -- a late/old snapshot is simply overwritten by a newer
//   one, never replayed (latest wins);
//   apollo_proc_up = staleness criterion (default 30s) -- a stale process only
//   yields a proc_up=0 tombstone, with no sample lines (that process's samples
//   leave the scrape surface together with the tombstone, and Prometheus-side
//   staleness handling naturally takes over, leaving no lingering old value);
//   body-size cap (default 4MB = the Droppable per-tick capacity contract) --
//   over the cap means count as rejected, do not overwrite the existing
//   snapshot, so a single process cannot leave megabytes resident each tick.
//
// Thread discipline: ingest is called inside the host's serve-loop tick
// (intake surface, single writer), render is called from the HTTP surface --
// both directions hold the lock, with a granularity of one ingest / one
// render, never spanning ticks. Platform-independent (pure memory + string
// assembly); builds on Windows as usual.
//
// The alert notifier is a separate surface (alert_notifier.hpp, L7): called
// directly at the 931 intake point, not through the hub; the webhook egress
// surface has shipped (alert_webhook.hpp). Proc liveness alerts (L8) read the
// same egress-surface criteria via proc_states(). Process-registration
// lifetime (stale entries are not evicted -- a resident proc_up=0 tombstone is
// the observable sign that "the process is down"; operations clears the table
// by restarting).

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace apollo::admin {

struct MetricsHubConfig {
    std::uint64_t stale_ms = 30000;               // apollo_proc_up staleness criterion
    std::size_t max_body_bytes = 4 * 1024 * 1024;  // Snapshot body-size cap
};

class MetricsHub {
public:
    explicit MetricsHub(MetricsHubConfig config = {});

    // Ingest one 931 snapshot. An empty proc or an over-cap body counts as
    // rejected and does not overwrite the existing snapshot.
    // seen_ms = the injected clock (the host's serve tick), so this seam never
    // reads the wall clock.
    void ingest(std::string proc, std::string body, std::uint64_t seen_ms);

    // Render the current /metrics text (computed per scrape). The
    // apollo_proc_up TYPE line appears only once; procs are ordered by name;
    // stale = tombstone (sample lines are omitted).
    std::string render(std::uint64_t now_ms) const;

    // Per-proc liveness (ordered by name; the up criterion is shared with the
    // render egress surface -- proc_up is synthesized on the egress surface
    // and is not part of the pushed body; the alert surface reads the same
    // criterion here). Clock rollback counts as not stale.
    std::vector<std::pair<std::string, bool>> proc_states(
        std::uint64_t now_ms) const;

    // Observation surface (acceptance / assertions)
    std::size_t procs() const;
    std::uint64_t ingested() const;
    std::uint64_t rejected() const;

private:
    struct ProcSnapshot {
        std::string body;
        std::uint64_t seen_ms = 0;
    };

    MetricsHubConfig config_;
    mutable std::mutex mutex_;
    std::map<std::string, ProcSnapshot> procs_;  // key = proc
    std::atomic<std::uint64_t> ingested_{0};
    std::atomic<std::uint64_t> rejected_{0};
};

}  // namespace apollo::admin
