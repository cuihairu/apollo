#pragma once
//
// MetricRegistry minimal set (P3-3 batch B).
//
// Design rationale:
//   - observability-watcher §14 object model: MetricRegistry = trend surface
//     ("metrics = trend, watcher = current state"; the current-state surface
//     belongs to the watcher tree in a later batch);
//   - net-abstraction §7 / G-5 two-part split: detection primitives embedded
//     in the owning module, aggregation in apps/exporter (dependency surface
//     ConsoleEvent/IConsoleEventSource);
//   - scripting-lua §6.1: one of the three O(1) onScriptFault actions = counter
//     increment, with label semantics `script_fault_total{module,kind}`;
//   - logging.md §5.1: a single exporter (admin serving /metrics) consumes this
//     registry's snapshot and assembles Prometheus text itself (no
//     prometheus-cpp dependency).
//
// Out of scope (not in this batch): control channel upstream, admin exporter,
// owning-module wiring, watcher tree/TraceBridge; metric lifetime = process
// lifetime, no unregistration — references returned by registration stay
// stable for the registry's lifetime, so owning modules should cache them and
// avoid lookups on hot paths.
//
// Note: registering the same name and labels as both a counter and a gauge is
// a caller error (the two maps are independent with no arbitration; both rows
// appear in a snapshot and the exporter side detects it).

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace apollo {
namespace core {
namespace metrics {

/// Label set (Prometheus exposition semantics; normalized to key order
/// before storage)
using Labels = std::vector<std::pair<std::string, std::string>>;

/// Monotonic counter (`*_total`-style: error counts / budget alert counts)
class Counter {
public:
    void increment(std::uint64_t n = 1) noexcept {
        value_.fetch_add(n, std::memory_order_relaxed);
    }

    std::uint64_t load() const noexcept {
        return value_.load(std::memory_order_relaxed);
    }

private:
    std::atomic<std::uint64_t> value_{0};
};

/// Advance a Counter from an absolute-value atomic (owning wiring: existing
/// link/egress counters are process-lifetime monotonic atomics whose load is
/// already the absolute value — incrementing directly would double-count the
/// base). The caller keeps a `last` shadow (previous tick's reading) and each
/// tick advances the delta: `counter_advance_to(c, last, now)`. now <= last
/// (a backstop beyond first-tick last=0 and monotonic atomics never going
/// backwards) does nothing.
inline void counter_advance_to(Counter& counter, std::uint64_t& last,
                               std::uint64_t now) noexcept {
    if (now > last) {
        counter.increment(now - last);
        last = now;
    }
}

/// Frame-latency-style histogram (Prometheus histogram semantics: bucket
/// counts + sum/count, bucket boundary le = less-than-or-equal; the exporter
/// side expands `_bucket{le=...}` cumulative + `_sum` + `_count`). Bucket
/// placement terms are decided by the consumer (cell frame latency = ms
/// tiers, 20ms aligned with the ADR-016 message-segment budget anchor);
/// bounds must be strictly increasing — not validated nor corrected;
/// non-increasing bounds silently misplace buckets, same caller-error stance
/// as cross-type registration under the same name. The +Inf tail bucket is
/// implicit and not recorded in bounds; buckets are stored non-cumulative
/// (observe is an O(1) hot path), cumulation happens in snapshot assembly.
class Histogram {
public:
    explicit Histogram(std::vector<double> bounds)
        : bounds_(std::move(bounds)), buckets_(bounds_.size() + 1) {}

    void observe(double v) noexcept {
        std::size_t idx = buckets_.size() - 1;  // backstop: +Inf tail bucket
        for (std::size_t i = 0; i < bounds_.size(); ++i) {
            if (v <= bounds_[i]) {
                idx = i;
                break;
            }
        }
        buckets_[idx].fetch_add(1, std::memory_order_relaxed);
        count_.fetch_add(1, std::memory_order_relaxed);
        // atomic<double>::fetch_add is a C++20 facility (not available at the
        // c++17 level); FP accumulation uses a CAS loop for cross-standard
        // availability
        double expected = sum_.load(std::memory_order_relaxed);
        while (!sum_.compare_exchange_weak(expected, expected + v,
                                           std::memory_order_relaxed)) {
        }
    }

    /// Bucket bounds (excludes the +Inf tail bucket; fixed at first
    /// registration)
    const std::vector<double>& bounds() const noexcept { return bounds_; }

    /// Non-cumulative count for a single bucket (i ∈ [0, bucket count);
    /// bucket count = number of bounds + 1 tail bucket)
    std::uint64_t bucket(std::size_t i) const noexcept {
        return buckets_[i].load(std::memory_order_relaxed);
    }

    std::uint64_t count() const noexcept {
        return count_.load(std::memory_order_relaxed);
    }

    double sum() const noexcept { return sum_.load(std::memory_order_relaxed); }

private:
    std::vector<double> bounds_;
    std::vector<std::atomic<std::uint64_t>> buckets_;  // non-cumulative buckets
    std::atomic<std::uint64_t> count_{0};
    std::atomic<double> sum_{0.0};
};

/// Up-or-down gauge (instantaneous values like queue depth / entity counts /
/// heartbeat version numbers)
class Gauge {
public:
    void add(std::int64_t delta) noexcept {
        value_.fetch_add(delta, std::memory_order_relaxed);
    }

    void store(std::int64_t v) noexcept {
        value_.store(v, std::memory_order_relaxed);
    }

    std::int64_t load() const noexcept {
        return value_.load(std::memory_order_relaxed);
    }

private:
    std::atomic<std::int64_t> value_{0};
};

class MetricRegistry {
public:
    /// Local instances are allowed (tests / independent aggregation domains);
    /// the process-wide default registry is via instance()
    MetricRegistry() = default;

    /// Process-wide default registry (same convention as LogManager::instance)
    static MetricRegistry& instance();

    /// Find or create a counter. Label order does not affect identity
    /// (compared by key order after normalization).
    Counter& counter(const std::string& name, Labels labels = {});

    /// Find or create a gauge. Same as above.
    Gauge& gauge(const std::string& name, Labels labels = {});

    /// Find or create a histogram (frame-latency style). bounds take effect
    /// only on first creation — repeat lookups return the existing instance
    /// (reference stability same as counter/gauge; callers cache the
    /// reference for hot paths).
    Histogram& histogram(const std::string& name, Labels labels,
                         std::vector<double> bounds);

    /// Snapshot (aggregation outlet for exporters): stable ordering by name +
    /// canonical label order, deterministic output.
    struct Sample {
        std::string name;
        Labels labels;
        bool is_counter = false;
        std::uint64_t counter_value = 0;
        std::int64_t gauge_value = 0;
        // Histogram trio (valid when is_histogram): bounds excludes +Inf;
        // buckets are cumulative counts (promoted form, last element = total
        // including the tail bucket)
        bool is_histogram = false;
        std::vector<double> histogram_bounds;
        std::vector<std::uint64_t> histogram_buckets;
        double histogram_sum = 0.0;
        std::uint64_t histogram_count = 0;
    };
    std::vector<Sample> snapshot() const;

private:
    struct CounterEntry {
        std::string name;
        Labels labels;
        Counter metric;
    };
    struct GaugeEntry {
        std::string name;
        Labels labels;
        Gauge metric;
    };
    // Histogram is non-movable (atomic members) — construct entries in place
    struct HistogramEntry {
        HistogramEntry(const std::string& n, Labels l, std::vector<double> b)
            : name(n), labels(std::move(l)), metric(std::move(b)) {}
        std::string name;
        Labels labels;
        Histogram metric;
    };

    mutable std::mutex mutex_;
    std::unordered_map<std::string, std::unique_ptr<CounterEntry>> counters_;
    std::unordered_map<std::string, std::unique_ptr<GaugeEntry>> gauges_;
    std::unordered_map<std::string, std::unique_ptr<HistogramEntry>> histograms_;
};

} // namespace metrics
} // namespace core
} // namespace apollo
