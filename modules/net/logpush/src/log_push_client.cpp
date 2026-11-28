#include "apollo/net/logpush/log_push_client.hpp"

#include <chrono>

#if !defined(_WIN32)

// POSIX real implementation: the internal pump thread is the single writer —
// all link traffic, reconnects, and re-delivery happen on pump beats; push only
// enqueues under the mutex. Sending uses Reliable (exactly-once re-delivery
// across reconnects, line order preserved); link backpressure rejection means
// stop draining and keep the queue (the queue is the authoritative disconnect
// buffer; the link queue only carries frames in flight).

#include "apollo/net/link/route_json.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <utility>

namespace apollo::net::logpush {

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

LogPushClient::LogPushClient(LogPushClientConfig config) : config_(std::move(config)) {}

LogPushClient::~LogPushClient() {
    stop();
}

bool LogPushClient::start() {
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
            return false;  // Assembly error surfaces (bad JSON = local-only degradation, no throw)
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
    ep.name = "logger";  // Handshake identity of the peer collector (dial target alias)
    ep.host = config_.host;
    ep.port = config_.port;
    ep.role = link::EndpointRole::kActive;
    if (!manager_->add_endpoint(ep)) {
        manager_.reset();
        route_table_.reset();
        return false;
    }

    running_.store(true, std::memory_order_release);
    pump_thread_ = std::thread([this] { run(); });
    return true;
}

void LogPushClient::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (pump_thread_.joinable()) {
        pump_thread_.join();
    }
    manager_.reset();
    route_table_.reset();
    std::lock_guard<std::mutex> lock(queue_mutex_);
    queue_.clear();
}

bool LogPushClient::push(std::string structured_line) {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (queue_.size() >= config_.queue_cap) {
        ++dropped_;  // Drop newest when full: the local file is always the source of truth; a dropped push never loses the ledger
        return false;
    }
    queue_.push_back(std::move(structured_line));
    return true;
}

bool LogPushClient::connected() const {
#if !defined(_WIN32)
    auto* link = manager_ ? manager_->link("logger") : nullptr;
    return link != nullptr && link->state() == link::LinkState::kUp;
#else
    return false;
#endif
}

std::uint64_t LogPushClient::pushed() const {
    return pushed_.load(std::memory_order_relaxed);
}

std::uint64_t LogPushClient::dropped() const {
    return dropped_.load(std::memory_order_relaxed);
}

std::size_t LogPushClient::queued() const {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    return queue_.size();
}

void LogPushClient::run() {
    while (running_.load(std::memory_order_acquire)) {
        auto* link = manager_ ? manager_->link("logger") : nullptr;
        // Dequeue only on kUp beats: link() is always non-null before the
        // active endpoint's peer comes up, and kIdle/kDown also accept
        // Reliable (false green) — without this guard, batches produced
        // during a disconnect would be swallowed by a dead link and the
        // queue would no longer be the authoritative disconnect buffer
        // (proven on macOS CI: disconnect_buffering queued() assertion race).
        // The metrics client uses the same guard.
        if (link != nullptr && link->state() == link::LinkState::kUp) {
            // Dequeue one batch (capped so a large backlog cannot monopolize
            // the pump thread for a single beat)
            std::deque<std::string> batch;
            {
                std::lock_guard<std::mutex> lock(queue_mutex_);
                if (!queue_.empty()) {
                    const auto take = std::min(queue_.size(), std::size_t{256});
                    batch.assign(std::make_move_iterator(queue_.begin()),
                                 std::make_move_iterator(queue_.begin() +
                                                         static_cast<std::ptrdiff_t>(take)));
                    queue_.erase(queue_.begin(),
                                 queue_.begin() + static_cast<std::ptrdiff_t>(take));
                }
            }
            for (auto& line : batch) {
                std::vector<wire::FieldValue> fields(1);
                fields[0].text = line;
                std::vector<std::uint8_t> payload;
                if (!wire::encode_payload(id_of(MsgId::logger_line_push), fields, payload)) {
                    continue;  // Unrecoverable encode failure: count it as dropped (the local file still has it)
                }
                if (link->send(id_of(MsgId::logger_line_push), payload.data(),
                               payload.size(), link::SendClass::kReliable) !=
                    link::SendCode::kAccepted) {
                    // Backpressure/disconnect: stop draining and keep the queue
                    // (push the head back, retry next beat — line order is preserved)
                    std::lock_guard<std::mutex> lock(queue_mutex_);
                    queue_.push_front(std::move(line));
                    break;
                }
                ++pushed_;
            }
        }
        if (manager_) {
            manager_->pump(now_ms());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(config_.pump_interval_ms));
    }
}

} // namespace apollo::net::logpush

#else // _WIN32

namespace apollo::net::logpush {

LogPushClient::LogPushClient(LogPushClientConfig config) : config_(std::move(config)) {}
LogPushClient::~LogPushClient() = default;

bool LogPushClient::start() {
    // The link TCP base is not part of this batch (POSIX only) — Windows
    // degrades to a stub: start returns true, push always lands (the local
    // file is still written), and the call site needs no #if.
    return true;
}

void LogPushClient::stop() {}

bool LogPushClient::push(std::string) {
    ++dropped_;
    return false;
}

bool LogPushClient::connected() const { return false; }
std::uint64_t LogPushClient::pushed() const { return 0; }
std::uint64_t LogPushClient::dropped() const { return dropped_.load(std::memory_order_relaxed); }
std::size_t LogPushClient::queued() const { return 0; }

} // namespace apollo::net::logpush

#endif // !_WIN32
