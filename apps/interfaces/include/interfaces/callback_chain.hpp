#pragma once

// Platform callback acceptance chain (todo L62): platform account/payment
// callbacks received at the interfaces ingress are snapshotted into the
// chain as soon as parsed; business execution (Lua / channel signature
// verification and delivery logic) drains on its own single writer — the
// ingress pump only enqueues and replies (202 accepted / 429 rejected at
// capacity), it runs no business logic. interfaces is a standalone process,
// so slow business neither blocks the ingress pump nor touches the game
// simulation.
//
// Contract shared with world AcceptanceQueue (ADR-016 bounded two-level
// watermarks): reject at the cap ceiling, report once on crossing the
// warning line and again after it falls back (hysteresis), rejections are
// explicitly acknowledged by the caller (429) — no silent dropping of old
// entries. The business side (single writer) adds two more budgets: a
// per-tick consumption limit (slow business cannot monopolize the writer
// for a whole tick) and staleness expiry (late callbacks are not executed,
// they are dropped and counted — the channel's retry semantics are the
// peer's responsibility; locally we do not chase old accounts).
//
// Single-writer discipline: drain() should be called by only one business
// thread (two-thread model: ingress pump thread enqueues, business thread
// consumes; or a single host thread pumps first, then drains). Queue state
// is lock-protected and cannot be corrupted, but execution order and
// counting semantics assume a single drain caller. The real Lua/business
// executor wiring = the pending-work account once P3 Base gameplay-intent
// vocabulary lands (this chain delivers the scheduling face).

#include "interfaces/http_ingress.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace interfaces {

// Callback snapshot: the complete fidelity face of the verification input.
// body = byte-identical original request body (not normalized);
// raw_request = byte-identical original request frame (request line + headers
// + body, header names retain their original casing).
struct CallbackRequest {
    std::uint64_t id{0};  // Acceptance sequence number (drain-side FIFO observation / idempotence test face)
    std::string method;
    std::string path;
    std::vector<std::pair<std::string, std::string>> headers;  // Names lowercased
    std::vector<std::uint8_t> body;
    std::vector<std::uint8_t> raw_request;
    std::int64_t received_ms{0};  // Acceptance time (steady_clock milliseconds, observation face)
};

// Build a snapshot from an ingress request (main and tests share this single
// construction point so the fidelity contract does not drift).
inline CallbackRequest snapshot(const HttpRequest& request) {
    CallbackRequest out;
    out.method = request.method;
    out.path = request.path;
    out.headers = request.headers;
    out.body = request.body;
    out.raw_request = request.raw_request;
    out.received_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count();
    return out;
}

struct CallbackChainConfig {
    std::size_t cap{1024};            // Reject-at-capacity line (same starting value as world AcceptanceQueue)
    std::size_t high_watermark{768};  // 75% warning line (report on crossing, again after fallback)
    std::size_t max_per_pump{64};     // Per-tick consumption limit (business execution budget)
    std::chrono::milliseconds expire_after{0};  // 0 = never expires; >0 = drop when past the staleness limit
};

class CallbackChain {
public:
    explicit CallbackChain(CallbackChainConfig config = {})
        : cap_(config.cap)
        , high_watermark_(config.high_watermark > config.cap ? config.cap
                                                             : config.high_watermark)
        , max_per_pump_(config.max_per_pump == 0 ? 1 : config.max_per_pump)
        , expire_after_(config.expire_after) {}

    struct PushResult {
        bool accepted{false};
        bool high_watermark{false};  // Warning line crossed by this enqueue (meaningful only when accepted)
        std::uint64_t id{0};         // Assigned acceptance number (0 when rejected)
    };

    // Ingress pump side: enqueue (reject at capacity = false; the caller
    // replies 429 — no silent dropping of old entries).
    PushResult push(CallbackRequest request) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.size() >= cap_) {
            ++rejected_;
            return {false, false, 0};
        }
        Entry entry;
        entry.request = std::move(request);
        entry.request.id = next_id_++;
        const std::uint64_t assigned_id = entry.request.id;
        if (expire_after_.count() > 0) {
            entry.deadline = std::chrono::steady_clock::now() + expire_after_;
        }
        queue_.push_back(std::move(entry));
        const bool high_watermark =
            queue_.size() >= high_watermark_ && !high_watermark_reported_;
        if (high_watermark) {
            high_watermark_reported_ = true;
        }
        return {true, high_watermark, assigned_id};
    }

    struct DrainStats {
        std::size_t executed{0};
        std::size_t expired{0};
        std::size_t failed{0};
    };

    // Business single-writer side: at most max_per_pump entries per tick.
    // An expired head is dropped first (counted as expired, does not consume
    // the budget); if business throws, count failed and keep the chain
    // running (continue with the rest of this tick's budget).
    DrainStats drain(const std::function<void(const CallbackRequest&)>& business) {
        DrainStats stats;
        for (std::size_t budget = max_per_pump_; budget > 0; --budget) {
            std::optional<CallbackRequest> item;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                while (!queue_.empty()) {
                    if (expire_after_.count() > 0 &&
                        std::chrono::steady_clock::now() > queue_.front().deadline) {
                        queue_.pop_front();
                        ++expired_;
                        ++stats.expired;
                        continue;  // Dropping does not consume the budget
                    }
                    auto entry = std::move(queue_.front());
                    queue_.pop_front();
                    if (queue_.size() < high_watermark_) {
                        high_watermark_reported_ = false;  // Watermark fell back, allow reporting again
                    }
                    item = std::move(entry.request);
                    break;
                }
            }
            if (!item) {
                break;
            }
            try {
                business(*item);
                ++executed_;
                ++stats.executed;
            } catch (const std::exception&) {
                ++failed_;
                ++stats.failed;
            }
        }
        return stats;
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size();
    }

    std::size_t cap() const { return cap_; }
    std::size_t high_watermark() const { return high_watermark_; }
    std::size_t max_per_pump() const { return max_per_pump_; }
    std::size_t rejected_count() const {
        return rejected_.load(std::memory_order_relaxed);
    }
    std::size_t executed_count() const {
        return executed_.load(std::memory_order_relaxed);
    }
    std::size_t expired_count() const {
        return expired_.load(std::memory_order_relaxed);
    }
    std::size_t failed_count() const {
        return failed_.load(std::memory_order_relaxed);
    }

private:
    struct Entry {
        CallbackRequest request;
        std::chrono::steady_clock::time_point deadline{};
    };

    mutable std::mutex mutex_;
    std::deque<Entry> queue_;
    std::size_t cap_;
    std::size_t high_watermark_;
    std::size_t max_per_pump_;
    std::chrono::milliseconds expire_after_;
    bool high_watermark_reported_{false};  // guarded by mutex_
    std::uint64_t next_id_{1};
    std::atomic<std::size_t> rejected_{0};
    std::atomic<std::size_t> executed_{0};
    std::atomic<std::size_t> expired_{0};
    std::atomic<std::size_t> failed_{0};
};

}  // namespace interfaces
