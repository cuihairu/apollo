#pragma once

#include "apollo_contract.h"
#include "apollo/net/linktrace/trace_context.hpp"
#include "apollo/protocol/messages.hpp"

#include <atomic>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace world_app {

namespace protocol = apollo::protocol;
namespace trace = apollo::net::trace;

// ADR-015(a)/ADR-017: intent envelope - the minimal carrier of "what to do"
// after the intake face decodes a request. It carries the raw frame
// (MessageHeader + body): the execution side (gameThread_) reuses the existing
// handler parse path, with O(1) header re-parsing.
// Two sources: the legacy RPC worker (request_id = 0, ack-on-accept unchanged)
// and the M1 link (M1 upper-layer wiring batch 2b-ii, where request_id is the
// contract upstream correlation key, carried back by the 929 cell_intent_ack
// delayed ack; 0 is not a correlation key).
// Trace subset carrier (P3-3 semantic-layer batch): goes upstream with 932
// internal_envelope (the bare 924-928 dual intake paths have no trace - the
// default zero value means unsampled, and the span emission face skips it with
// zero overhead).
struct IntentEnvelope {
    protocol::MessageType type{};
    std::vector<uint8_t> frame;
    protocol::SessionID session_id{};
    std::uint64_t request_id = 0;  // M1 delayed-ack correlation key; 0 = legacy / no ack
    trace::TraceContext trace{};   // trace_id + sender parent + sampling flag
    std::uint64_t received_ms = 0; // intake time (WorldApp span timing origin)
};

// Intake/drain contract codes (m1_link_server.hpp takes them from here; after
// the L98 execution/management split, the execution kernel CellApp depends only
// on this header and carries no transport header).
// M1 error codes (errors.xml contract error table; 0 = success).
inline constexpr std::int32_t kIntentAckOk = 0;
inline constexpr std::int32_t kIntentAckInternal = 2001;        // internal
inline constexpr std::int32_t kIntentAckBackpressure = 2101;    // cell_backpressure

// World drain state machine values (956/957 contract face; gateway 954 uses
// the same values).
inline constexpr std::int32_t kWorldDrainServing = 0;
inline constexpr std::int32_t kWorldDrainDraining = 1;
inline constexpr std::int32_t kWorldDrainDrained = 2;

// Cell registration intake codes (960/961 contract face, L101 registration
// first slice; the 961 code field).
inline constexpr std::int32_t kCellRegisterAccepted = 1;
inline constexpr std::int32_t kCellRegisterAcceptedIdempotent = 2;  // same id + epoch refresh
inline constexpr std::int32_t kCellRegisterRejectedStaleEpoch = 3;  // stale epoch cannot overwrite
inline constexpr std::int32_t kCellRegisterRejectedInvalid = 4;     // invalid cell_id/epoch
inline constexpr std::int32_t kCellRegisterRejectedIncompatible = 5;  // contract compat projection mismatch
inline constexpr std::int32_t kCellRegisterRejectedCredential = 6;  // startup credential mismatch/not proven

// Contract compatibility projection (960 version/compatibility adjudication
// slice, not closed out in L109): the kInternalHash hex string folded to int64
// via FNV-1a 64 - the value declared by the cell and adjudicated by World must
// match for intake (the version face of "World verifies ownership, version and
// identity" in §4.3); 0 = undeclared, rejected as unverifiable.
// The compatibility-range whitelist and version negotiation for mixed-version
// rolling upgrades come with the protocol-update batch (§9 process replacement
// supporting protocol updates). Dual-domain contract (sdk-contract §11.3):
// internal-only changes move only kInternalHash, leaving the client-handshake
// kClientHash untouched - taking the internal domain makes this projection
// exactly the cell<->World control protocol fingerprint.
inline constexpr std::int64_t contract_compat_projection() {
    const char* s = apollo::contract::gen::kInternalHash;
    std::uint64_t h = 14695981039346656037ull;  // FNV-1a 64 offset basis
    for (; *s; ++s) {
        h ^= static_cast<std::uint8_t>(*s);
        h *= 1099511628211ull;  // FNV-1a 64 prime
    }
    return static_cast<std::int64_t>(h);
}

// Cell retire intent command/receipt codes (963/966 contract face, L104 retire
// management command face): op uses the contract vocabulary of the 963 operation
// field; code uses the contract vocabulary of the 966 code field.
inline constexpr std::int32_t kCellRetireOpBegin = 1;
inline constexpr std::int32_t kCellRetireOpCancel = 2;
inline constexpr std::int32_t kCellRetireBegun = 1;
inline constexpr std::int32_t kCellRetireCancelled = 2;
inline constexpr std::int32_t kCellRetireRejectedUnknownCell = 3;   // target not registered
inline constexpr std::int32_t kCellRetireRejectedInvalid = 4;       // unknown op / invalid cell_id

// Dynamic creation allocation intake codes (970/971 contract face, L134 dynamic
// creation allocation path batch): code uses the contract vocabulary of the 971
// code field.
inline constexpr std::int32_t kSpaceCreateOk = 0;
inline constexpr std::int32_t kSpaceCreateRejectedCellUnfit = 1;  // target cell unregistered/not ready/draining/retiring/capability mismatch
inline constexpr std::int32_t kSpaceCreateRejectedJournal = 2;    // journal write failed / frozen for missing journal evidence

// ADR-016: acceptance queue - bounded with two watermark levels (warning line
// + hard-cap rejection; no dropping of old entries, no silence).
// The numeric contract = tick-budget anchoring (ADR-016 #3) + measured
// calibration (2026-10-11, P3-2 batch D, min of three examples/benchmark
// --acceptance runs, lower-bound contract under load noise): intake + execution
// queue side total ~0.1us/intent (min), draining all 1024 entries at cap
// ~= 0.10ms < the 20ms message-segment budget (~194x headroom) - the drain side
// is far from the constraint, capacity is the limiting dimension (full-capacity
// 5000 CCU steady state ~= 2500 intents/tick = 244% of cap; saturation is the
// designed consumption face of the rejection path). Values stay at their
// starting figures.
class AcceptanceQueue {
public:
    // cap 1024: single-scene tier (100 players ~= 50 intents/tick) ~20x
    // headroom, large-scene tier (1000 players ~= 500 intents/tick) ~2x
    // headroom; warning line 768 = 75%, with watermark hysteresis leaving room
    // to fall back
    static constexpr std::size_t kDefaultCap = 1024;
    static constexpr std::size_t kDefaultHighWatermark = 768;

    struct PushResult {
        bool accepted{false};
        bool high_watermark{false};  // crossed the warning line after this push (meaningful only when accepted)
    };

    explicit AcceptanceQueue(
        std::size_t cap = kDefaultCap,
        std::size_t high_watermark = kDefaultHighWatermark)
        : cap_(cap)
        , high_watermark_(high_watermark > cap ? cap : high_watermark) {}

    // worker thread: enqueue (reject at cap = false). No dropping of old
    // entries, no silence - rejection is explicitly acked by the caller.
    PushResult push(IntentEnvelope intent) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.size() >= cap_) {
            ++rejected_;
            return {false, false};
        }
        queue_.push_back(std::move(intent));
        const bool hw = queue_.size() >= high_watermark_ && !high_watermark_reported_;
        if (hw) {
            high_watermark_reported_ = true;  // report the crossing once; report again after falling back (hysteresis)
        }
        return {true, hw};
    }

    // gameThread_: pop one at the tick boundary (nullopt if empty)
    std::optional<IntentEnvelope> try_pop() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.empty()) {
            return std::nullopt;
        }
        auto intent = std::move(queue_.front());
        queue_.pop_front();
        if (queue_.size() < high_watermark_) {
            high_watermark_reported_ = false;  // hysteresis on falling back; allow a warning on the next crossing
        }
        return intent;
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size();
    }

    std::size_t rejected_count() const {
        return rejected_.load(std::memory_order_relaxed);
    }

    std::size_t cap() const { return cap_; }
    std::size_t high_watermark() const { return high_watermark_; }

private:
    mutable std::mutex mutex_;
    std::deque<IntentEnvelope> queue_;
    std::size_t cap_;
    std::size_t high_watermark_;
    bool high_watermark_reported_{false};  // guarded by mutex_
    std::atomic<std::size_t> rejected_{0};
};

} // namespace world_app
