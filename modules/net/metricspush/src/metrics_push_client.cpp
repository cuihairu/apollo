#include "apollo/net/metricspush/metrics_push_client.hpp"

#include <chrono>

#if !defined(_WIN32)

// POSIX real implementation: the internal pump thread is the single writer
// for all link traffic/reconnects, and snapshot pulls (provider) also happen
// on the pump thread. Division of labor with logpush (see header note): no
// queue, kDroppable, periodic push — the beat advances whether or not the
// frame is accepted (a dropped beat is never backloged); a non-accepted frame
// is simply dropped for this beat (the newest snapshot wins, never re-sent).
// The kUp guard is mandatory: link() is always non-null before handshaking
// the active endpoint, and Droppable also accepts during kHandshaking —
// without the guard, stale snapshots would be pushed before handshaking.

#include "apollo/net/link/route_json.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"

#include <cstddef>
#include <fstream>
#include <sstream>
#include <utility>

namespace apollo::net::metricspush {

namespace {

namespace link = apollo::net::link;
namespace wire = apollo::net::wire;

using apollo::contract::gen::MsgId;

constexpr std::uint16_t id_of(MsgId id) {
    return static_cast<std::uint16_t>(id);
}

// Monotonic milliseconds (pump beat; same clock source as the kernel-injected timing)
std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

} // namespace

MetricsPushClient::MetricsPushClient(MetricsPushClientConfig config,
                                     SnapshotProvider provider)
    : config_(std::move(config)), provider_(std::move(provider)) {}

MetricsPushClient::~MetricsPushClient() {
    stop();
}

bool MetricsPushClient::start() {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }
    route_table_ = std::make_unique<link::RouteTable>();
    if (!config_.route_json.empty()) {
        std::ifstream in(config_.route_json, std::ios::binary);
        std::ostringstream buffer;
        if (in) {
            buffer << in.rdbuf();
        }
#if APOLLO_NET_LINK_HAS_JSON
        if (!link::load_route_table_json(buffer.str(), *route_table_)) {
            route_table_.reset();
            return false;  // Assembly error surfaces (bad JSON = degraded with no push face, no throw)
        }
#else
        route_table_.reset();
        return false;
#endif
    } else {
        route_table_.reset();
        return false;
    }

    link::LinkManagerConfig mc;
    mc.self_name = config_.self_name;
    mc.route_version = link::route_version_from_hash(route_table_->schema_hash());
        mc.compat_route_versions = link::compat_route_versions_from_env();
    manager_ = std::make_unique<link::LinkManager>(mc);

    link::EndpointConfig ep;
    ep.name = "metrics";  // Handshake identity of the peer admin exporter (dial target alias)
    ep.host = config_.host;
    ep.port = config_.port;
    ep.role = link::EndpointRole::kActive;
    if (!manager_->add_endpoint(ep)) {
        manager_.reset();
        route_table_.reset();
        return false;
    }

    running_.store(true, std::memory_order_release);
    last_push_ms_ = 0;  // Push on the first beat (the first snapshot goes up as soon as the link reaches kUp)
    pump_thread_ = std::thread([this] { run(); });
    return true;
}

void MetricsPushClient::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (pump_thread_.joinable()) {
        pump_thread_.join();
    }
    manager_.reset();
    route_table_.reset();
}

bool MetricsPushClient::connected() const {
    auto* link = manager_ ? manager_->link("metrics") : nullptr;
    return link != nullptr && link->state() == link::LinkState::kUp;
}

std::uint64_t MetricsPushClient::pushed() const {
    return pushed_.load(std::memory_order_relaxed);
}

std::uint64_t MetricsPushClient::dropped() const {
    return dropped_.load(std::memory_order_relaxed);
}

void MetricsPushClient::run() {
    while (running_.load(std::memory_order_acquire)) {
        auto* link = manager_ ? manager_->link("metrics") : nullptr;
        if (link != nullptr && link->state() == link::LinkState::kUp) {
            const std::uint64_t now = now_ms();
            if (now - last_push_ms_ >= config_.push_interval_ms) {
                // No queue: pull one snapshot, send one frame; the beat advances
                // whether or not the frame is accepted (dropping this beat is fine —
                // the next beat's fresh snapshot naturally catches up — newest wins, never re-sent)
                std::vector<wire::FieldValue> fields(2);
                fields[0].text = config_.self_name;
                fields[1].text = provider_ ? provider_() : std::string{};
                std::vector<std::uint8_t> payload;
                if (wire::encode_payload(id_of(MsgId::metrics_snapshot), fields,
                                         payload) &&
                    link->send(id_of(MsgId::metrics_snapshot), payload.data(),
                               payload.size(), link::SendClass::kDroppable) ==
                        link::SendCode::kAccepted) {
                    ++pushed_;
                } else {
                    ++dropped_;  // Encode failure/backpressure/disconnect: drop this beat (no queue)
                }
                last_push_ms_ = now;
            }
        }
        if (manager_) {
            manager_->pump(now_ms());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(config_.pump_interval_ms));
    }
}

} // namespace apollo::net::metricspush

#else // _WIN32

namespace apollo::net::metricspush {

MetricsPushClient::MetricsPushClient(MetricsPushClientConfig config,
                                     SnapshotProvider provider)
    : config_(std::move(config)), provider_(std::move(provider)) {}
MetricsPushClient::~MetricsPushClient() = default;

bool MetricsPushClient::start() {
    // The link TCP base is not part of this batch (POSIX only) — Windows
    // degrades to a stub: start returns true, no push face (pushed/dropped
    // are always 0), and the call site needs no #if.
    return true;
}

void MetricsPushClient::stop() {}

bool MetricsPushClient::connected() const { return false; }
std::uint64_t MetricsPushClient::pushed() const { return 0; }
std::uint64_t MetricsPushClient::dropped() const { return 0; }

} // namespace apollo::net::metricspush

#endif // !_WIN32

namespace apollo::net::metricspush {

namespace {

// Escape label values (Prometheus text format: \\ \" \n)
void append_escaped(std::ostringstream& out, const std::string& value) {
    for (const char c : value) {
        switch (c) {
        case '\\': out << "\\\\"; break;
        case '"': out << "\\\""; break;
        case '\n': out << "\\n"; break;
        default: out << c; break;
        }
    }
}

} // namespace

// Pure string assembly with no platform dependency — shared across platforms
// (the Windows stub only covers the push face).
std::string render_exposition(
    const std::vector<apollo::core::metrics::MetricRegistry::Sample>& samples,
    const std::string& proc) {
    std::ostringstream out;
    const std::string* last_name = nullptr;
    for (const auto& sample : samples) {
        if (last_name == nullptr || *last_name != sample.name) {
            // Emit the TYPE line once per metric name (stable snapshot sort keeps same-name samples adjacent)
            out << "# TYPE " << sample.name << ' '
                << (sample.is_counter
                        ? "counter"
                        : (sample.is_histogram ? "histogram" : "gauge"))
                << '\n';
            last_name = &sample.name;
        }
        if (sample.is_histogram) {
            // Histogram family: cumulative _bucket{le=...} buckets (last bucket +Inf)
            // plus _sum and _count (Prometheus text face); le values use the
            // stream's default double formatting
            for (std::size_t i = 0; i < sample.histogram_bounds.size(); ++i) {
                out << sample.name << "_bucket{proc=\"";
                append_escaped(out, proc);
                out << "\",le=\"" << sample.histogram_bounds[i] << "\"} "
                    << sample.histogram_buckets[i] << '\n';
            }
            out << sample.name << "_bucket{proc=\"";
            append_escaped(out, proc);
            out << "\",le=\"+Inf\"} "
                << (sample.histogram_buckets.empty()
                        ? 0
                        : sample.histogram_buckets.back())
                << '\n';
            out << sample.name << "_sum{proc=\"";
            append_escaped(out, proc);
            out << "\"} " << sample.histogram_sum << '\n';
            out << sample.name << "_count{proc=\"";
            append_escaped(out, proc);
            out << "\"} " << sample.histogram_count << '\n';
            continue;
        }
        out << sample.name << "{proc=\"";
        append_escaped(out, proc);
        out << '"';
        for (const auto& kv : sample.labels) {
            out << ',' << kv.first << "=\"";
            append_escaped(out, kv.second);
            out << '"';
        }
        out << "} ";
        if (sample.is_counter) {
            out << sample.counter_value;
        } else {
            out << sample.gauge_value;
        }
        out << '\n';
    }
    return out.str();
}

} // namespace apollo::net::metricspush
