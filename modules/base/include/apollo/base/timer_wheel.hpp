#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace apollo::base {

/// Hierarchical timing wheel (G-4 timer wheel placement, architecture-review §16.8-④: the data structure lives in
/// modules/base, driving authority stays with the game loop, and callbacks execute directly on the owning thread — unlike
/// skynet, there is no standalone timer thread).
///
/// Semantic contract:
/// - Single writer: no locks or atomics, all state owned by the driving thread; schedule/cancel may be called inside callbacks
///   (re-entrancy safe), but advance must not be called again (single drive point, guarded by an assert).
/// - Fed-clock driving: advance(now_ms) receives a monotonic millisecond clock injected by the caller at a fixed main-loop stage;
///   the component never reads the system clock, spawns threads, or sleeps; a backwards time step is a no-op (tolerates bad clock feeding).
/// - O(1) schedule/cancel: hierarchical hashed wheel (Varghese & Lauck; same shape as the skynet five-level wheel),
///   only level 0 fires; higher levels cascade down at page boundaries — deadlines fire on the exact tick, never early, never lost;
///   beyond-window timers stay in the top-level bucket and step down at page boundaries, so the coverage window is unbounded.
/// - Catch-up semantics: a large clock jump advances tick by tick; entries due during a stall fire in order on recovery
///   (periodic entries fire once per elapsed period, one-shot entries fire on the ticks they pass through).
/// - Periodic re-arm uses absolute ticks (deadline += interval) — zero drift as long as the fed clock is not late;
///   after a stall, re-arming continues from the current tick (max(deadline+interval, now+1); no retroactive catch-up into the past).
/// - Callback exceptions propagate upward (the component does not swallow them); state stays consistent after an interrupting exception (unlinked entries are marked,
///   slots pending recycling are lazily cleaned on the next schedule/advance).
///
/// Parameters: tick_ms = lower bound of deadline precision; slots = slots per level (power of two); levels = level count.
/// The clock origin is injected at construction via start_ms (the fed clock shares that origin — a large unix-millisecond origin does not force stepping from
/// tick 0). Out-of-range constructor parameters are defensively clamped (tick_ms>=1, slots rounded up to a power of two,
/// levels>=2); no silent UB.
class TimerWheel {
public:
    using TimerId = std::uint64_t;              ///< (generation << 32) | slot index; 0 = invalid
    using Callback = std::function<void(TimerId)>;

    explicit TimerWheel(std::uint32_t tick_ms = 10, std::uint32_t slots = 64,
                        std::uint32_t levels = 5, std::uint64_t start_ms = 0);

    /// One-shot: fires once after delay_ms (sub-tick counts as one tick, 0 = next tick).
    TimerId schedule_after(std::uint64_t delay_ms, Callback cb);

    /// Periodic: first fires after interval_ms, then once every interval_ms until cancel.
    TimerId schedule_interval(std::uint64_t interval_ms, Callback cb);

    /// Cancel a registered entry. Already fired / not found / double cancel / stale id (after slot reuse) = false.
    bool cancel(TimerId id);

    /// Advance to now_ms and fire entries due along the way (executed one by one on this thread, same-tick entries in firing order).
    /// Returns the number fired this call. An empty wheel snaps straight to the time edge on large jumps (nothing due to fire).
    std::size_t advance(std::uint64_t now_ms);

    [[nodiscard]] std::size_t size() const noexcept { return live_count_; }
    [[nodiscard]] bool empty() const noexcept { return live_count_ == 0; }
    [[nodiscard]] std::uint32_t tick_ms() const noexcept { return tick_ms_; }
    /// Time edge currently advanced to (milliseconds, tick-granularity aligned)
    [[nodiscard]] std::uint64_t current_ms() const noexcept {
        return now_tick_ * static_cast<std::uint64_t>(tick_ms_);
    }

private:
    static constexpr std::uint32_t kNil = 0xFFFFFFFFu;

    struct Node {
        Callback callback;
        std::uint64_t deadline_tick = 0;   ///< Absolute deadline tick
        std::uint64_t interval_ticks = 0;  ///< Periodic tick spacing (0 = one-shot)
        std::uint32_t generation = 1;      ///< Slot-reuse generation (stale-id criterion; always >= 1)
        std::uint32_t level = 0;
        std::uint32_t slot = 0;
        std::uint32_t prev = kNil;         ///< Intrusive doubly-linked list within a bucket / the firing queue
        std::uint32_t next = kNil;
        bool live = false;
    };

    static TimerId make_id(std::uint32_t index, std::uint32_t generation) {
        return (static_cast<std::uint64_t>(generation) << 32) | index;
    }

    TimerId allocate(Callback cb, std::uint64_t deadline_ticks, std::uint64_t interval_ticks);
    void place(std::uint32_t index);
    void unlink(std::uint32_t index);
    void cascade(std::uint32_t level, std::uint32_t slot);
    std::size_t fire_slot(std::uint32_t slot);
    void drain_garbage();

    std::uint32_t tick_ms_;
    std::uint32_t slots_;
    std::uint32_t bits_;     ///< log2(slots_)
    std::uint32_t levels_;
    std::uint64_t now_tick_ = 0;
    std::size_t live_count_ = 0;
    bool advancing_ = false;
    std::vector<Node> arena_;
    std::vector<std::uint32_t> free_list_;   /// Recycled slots (directly reusable)
    std::vector<std::uint32_t> garbage_;     /// Slots pending recycling (bookkept during fire/cancel, lazily cleaned)
    std::vector<std::uint32_t> heads_;       /// levels_ * slots_ bucket heads (kNil = empty)
};

} // namespace apollo::base
