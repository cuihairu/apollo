#include "admin/metrics_hub.hpp"

#include <sstream>
#include <utility>
#include <vector>

namespace apollo::admin {

namespace {

// Label value escaping (Prometheus text format: \\ \" \n -- identical to the
// source-side render_exposition; the cross-process contract must match, or the
// proc label the exporter splices in will land on the wrong line)
std::string escape_label_value(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (const char c : value) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        default: out.push_back(c); break;
        }
    }
    return out;
}

}  // namespace

MetricsHub::MetricsHub(MetricsHubConfig config) : config_(config) {}

void MetricsHub::ingest(std::string proc, std::string body, std::uint64_t seen_ms) {
    if (proc.empty() || body.size() > config_.max_body_bytes) {
        ++rejected_;  // Over-limit does not overwrite the existing snapshot
                      // (last-wins only counts qualified updates)
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = procs_.find(proc);
    if (it == procs_.end()) {
        // Construct the key from the moved proc (the map owns the copy; this
        // seam no longer reads proc)
        it = procs_.emplace(std::move(proc), ProcSnapshot{}).first;
    }
    it->second.body = std::move(body);
    it->second.seen_ms = seen_ms;
    ++ingested_;
}

std::string MetricsHub::render(std::uint64_t now_ms) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::ostringstream out;
    out << "# TYPE apollo_proc_up gauge\n";
    for (const auto& kv : procs_) {
        const ProcSnapshot& snap = kv.second;
        // Clock rollback (caused by the host switching injected clock sources)
        // counts as not stale; do not mark it dead
        const bool fresh = (snap.seen_ms > now_ms)
                               ? true
                               : (now_ms - snap.seen_ms <= config_.stale_ms);
        out << "apollo_proc_up{proc=\"" << escape_label_value(kv.first) << "\"} "
            << (fresh ? 1 : 0) << '\n';
        if (fresh && !snap.body.empty()) {
            out << snap.body;  // Already carries the proc label (rendered at
                               // the source); spliced in verbatim, no parsing
        }
    }
    return out.str();
}

std::vector<std::pair<std::string, bool>> MetricsHub::proc_states(
    std::uint64_t now_ms) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::pair<std::string, bool>> states;
    states.reserve(procs_.size());
    for (const auto& kv : procs_) {
        const ProcSnapshot& snap = kv.second;
                // Same as render: clock rollback (caused by the host switching
        // injected clock sources) counts as not stale; do not mark it dead
        const bool fresh = (snap.seen_ms > now_ms)
                               ? true
                               : (now_ms - snap.seen_ms <= config_.stale_ms);
        states.emplace_back(kv.first, fresh);
    }
    return states;
}

std::size_t MetricsHub::procs() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return procs_.size();
}

std::uint64_t MetricsHub::ingested() const {
    return ingested_.load(std::memory_order_relaxed);
}

std::uint64_t MetricsHub::rejected() const {
    return rejected_.load(std::memory_order_relaxed);
}

}  // namespace apollo::admin
