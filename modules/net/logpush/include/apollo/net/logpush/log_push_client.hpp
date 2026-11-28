#pragma once

// Log push client (L4: the send face of the logging.md §5 collector shape —
// the transport adapter for the second outlet of each process's dual-outlet
// logger; the landing face of ADR-013's "keep the push interface" decision).
//
// Disconnect degradation (logging.md §5 failure semantics): an internal
// bounded queue buffers frames (collector down = local writes only), then
// re-delivers in order after reconnect; the queue drops newest when full and
// counts it (the local file is always the source of truth; a dropped push
// never loses the ledger). Collection never constitutes a runtime dependency:
// push does not block, does not throw, and gives no business feedback.
//
// Threading discipline: push may be called from any thread on the logger write
// path (it enqueues under the mutex and returns); all link traffic,
// reconnects, and re-delivery happen on the internal pump thread (single
// writer). Link face = InterServerLink active endpoint → collector
// (apps/logger serve).
//
// Windows: the link TCP base is not part of this batch (POSIX only) — degrades
// to a stub (push always lands; the local file is still written), no #if at
// call sites.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>

#if !defined(_WIN32)
#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_table.hpp"
#include <thread>
#endif

namespace apollo::net::logpush {

struct LogPushClientConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 9102;    // collector serve listen port
    std::string route_json;       // Contract route JSON path (empty = start fails visibly)
    std::string self_name;        // This process's component name (handshake identity shares the proc key source)
    std::size_t queue_cap = 4096; // Disconnect buffer cap (drops newest when full)
    std::uint32_t pump_interval_ms = 50;
};

class LogPushClient {
public:
    explicit LogPushClient(LogPushClientConfig config);
    ~LogPushClient();

    LogPushClient(const LogPushClient&) = delete;
    LogPushClient& operator=(const LogPushClient&) = delete;

    // Assembly (missing route table / bad path = false, degrading to local-only, no throw)
    bool start();
    void stop();

    // Call face for the logger write path: enqueue and return (returns false
    // when the queue is full and the newest frame is dropped). Line content =
    // the raw structured line (six-key logfmt, structured.h contract).
    bool push(std::string structured_line);

    // Observation face
    bool connected() const;
    std::uint64_t pushed() const;   // Accepted by the link (including disconnect-queued frames)
    std::uint64_t dropped() const;  // Rejected because the queue was full
    std::size_t queued() const;

private:
    void run();

    LogPushClientConfig config_;
    std::deque<std::string> queue_;
    mutable std::mutex queue_mutex_;  // const lock for the queued() observation face
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> pushed_{0};
    std::atomic<std::uint64_t> dropped_{0};

#if !defined(_WIN32)
    std::unique_ptr<link::RouteTable> route_table_;
    std::unique_ptr<link::LinkManager> manager_;
    std::thread pump_thread_;
#endif
};

} // namespace apollo::net::logpush
