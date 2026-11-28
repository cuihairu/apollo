#include "apollo/base/timer_wheel.hpp"

#include <cassert>

namespace apollo::base {
namespace {

std::uint32_t log2_floor(std::uint32_t value) {
    std::uint32_t bits = 0;
    while ((std::uint64_t{1} << (bits + 1)) <= value) {
        ++bits;
    }
    return bits;
}

} // namespace

TimerWheel::TimerWheel(std::uint32_t tick_ms, std::uint32_t slots, std::uint32_t levels,
                       std::uint64_t start_ms)
    : tick_ms_(tick_ms), slots_(slots), levels_(levels) {
    // Defensive clamping (no UB path even in Release without asserts): tick spacing >= 1, slot count a power of two, levels >= 2
    if (tick_ms_ == 0) {
        tick_ms_ = 1;
    }
    while (slots_ < 2 || (slots_ & (slots_ - 1)) != 0) {
        ++slots_;
    }
    if (levels_ < 2) {
        levels_ = 2;
    }
    bits_ = log2_floor(slots_);
    now_tick_ = start_ms / tick_ms_;
    heads_.assign(static_cast<std::size_t>(levels_) * slots_, kNil);
}

TimerWheel::TimerId TimerWheel::schedule_after(std::uint64_t delay_ms, Callback cb) {
    const std::uint64_t ticks = std::max<std::uint64_t>(1, (delay_ms + tick_ms_ - 1) / tick_ms_);
    return allocate(std::move(cb), now_tick_ + ticks, 0);
}

TimerWheel::TimerId TimerWheel::schedule_interval(std::uint64_t interval_ms, Callback cb) {
    const std::uint64_t ticks = std::max<std::uint64_t>(1, (interval_ms + tick_ms_ - 1) / tick_ms_);
    return allocate(std::move(cb), now_tick_ + ticks, ticks);
}

bool TimerWheel::cancel(TimerId id) {
    if (id == 0 || arena_.empty()) {
        return false;
    }
    const std::uint32_t index = static_cast<std::uint32_t>(id & 0xFFFFFFFFu);
    if (index >= arena_.size()) {
        return false;
    }
    Node& node = arena_[index];
    if (!node.live || node.generation != static_cast<std::uint32_t>(id >> 32)) {
        return false;
    }
    unlink(index);
    node.live = false;
    --live_count_;
    garbage_.push_back(index);
    return true;
}

std::size_t TimerWheel::advance(std::uint64_t now_ms) {
    assert(!advancing_ && "advance 不得重入：驱动点唯一（主循环固定阶段），回调内禁再驱动");
    const std::uint64_t target = now_ms / tick_ms_;
    if (live_count_ == 0) {
        // Empty-wheel snap: nothing is due, so align straight to the time edge (same for a large-origin cold start / long idle)
        if (target > now_tick_) {
            now_tick_ = target;
        }
        drain_garbage();
        return 0;
    }
    advancing_ = true;
    std::size_t fired = 0;
    while (now_tick_ < target) {
        ++now_tick_;
        // Page-boundary cascade (higher -> lower levels): the level L page window = slots^L ticks; the first tick of a page demotes the new page bucket.
        // Higher levels first — entries demoted from higher levels on this tick are not moved again.
        for (std::uint32_t level = levels_ - 1; level >= 1; --level) {
            if ((now_tick_ & ((std::uint64_t{1} << (bits_ * level)) - 1)) == 0) {
                const std::uint32_t slot =
                    static_cast<std::uint32_t>((now_tick_ >> (bits_ * level)) & (slots_ - 1));
                cascade(level, slot);
            }
        }
        fired += fire_slot(static_cast<std::uint32_t>(now_tick_ & (slots_ - 1)));
    }
    advancing_ = false;
    drain_garbage();
    return fired;
}

TimerWheel::TimerId TimerWheel::allocate(Callback cb, std::uint64_t deadline_ticks,
                                         std::uint64_t interval_ticks) {
    drain_garbage();
    std::uint32_t index;
    if (!free_list_.empty()) {
        index = free_list_.back();
        free_list_.pop_back();
        ++arena_[index].generation;
    } else {
        if (arena_.size() >= kNil) {
            return 0; // Slots exhausted (2^32-1 timers — unreachable in practice, defensive exit)
        }
        index = static_cast<std::uint32_t>(arena_.size());
        arena_.emplace_back();
    }
    Node& node = arena_[index];
    node.callback = std::move(cb);
    node.deadline_tick = deadline_ticks;
    node.interval_ticks = interval_ticks;
    node.live = true;
    node.prev = kNil;
    node.next = kNil;
    ++live_count_;
    place(index);
    return make_id(index, node.generation);
}

void TimerWheel::place(std::uint32_t index) {
    Node& node = arena_[index];
    // Minimal level L: deadline and now share a page at level L+1 (page window slots^(L+1) ticks) —
    // same-page means this level can address it exactly; if every level is cross-page, it stays at the top level (beyond-window timers demote at page boundaries).
    std::uint32_t level = 0;
    while (level + 1 < levels_ &&
           (node.deadline_tick >> (bits_ * (level + 1))) != (now_tick_ >> (bits_ * (level + 1)))) {
        ++level;
    }
    const std::uint32_t slot =
        static_cast<std::uint32_t>((node.deadline_tick >> (bits_ * level)) & (slots_ - 1));
    node.level = level;
    node.slot = slot;
    const std::uint32_t head = heads_[static_cast<std::size_t>(level) * slots_ + slot];
    node.prev = kNil;
    node.next = head;
    if (head != kNil) {
        arena_[head].prev = index;
    }
    heads_[static_cast<std::size_t>(level) * slots_ + slot] = index;
}

void TimerWheel::unlink(std::uint32_t index) {
    Node& node = arena_[index];
    // Intrusive-list unlink: holds both inside a bucket (including at the head) and in the firing queue whose whole bucket was detached
    if (node.prev != kNil) {
        arena_[node.prev].next = node.next;
    } else if (heads_[static_cast<std::size_t>(node.level) * slots_ + node.slot] == index) {
        heads_[static_cast<std::size_t>(node.level) * slots_ + node.slot] = node.next;
    }
    if (node.next != kNil) {
        arena_[node.next].prev = node.prev;
    }
    node.prev = kNil;
    node.next = kNil;
}

void TimerWheel::cascade(std::uint32_t level, std::uint32_t slot) {
    const std::size_t bucket = static_cast<std::size_t>(level) * slots_ + slot;
    std::uint32_t index = heads_[bucket];
    heads_[bucket] = kNil;
    while (index != kNil) {
        const std::uint32_t next = arena_[index].next;
        arena_[index].prev = kNil;
        arena_[index].next = kNil;
        if (arena_[index].live) {
            place(index); // Re-arm by absolute tick: demote or stay at a high level
        }
        index = next;
    }
}

std::size_t TimerWheel::fire_slot(std::uint32_t slot) {
    std::size_t fired = 0;
    std::uint32_t index = heads_[slot];
    heads_[slot] = kNil;
    // Detach the whole bucket before processing nodes — schedule/cancel inside callbacks cannot corrupt bucket structure;
    // no node reference is held across a callback (a callback may allocate and reallocate the arena, so everything goes by index).
    while (index != kNil) {
        const std::uint32_t next = arena_[index].next;
        arena_[index].prev = kNil;
        arena_[index].next = kNil;
        if (arena_[index].live) {
            const bool periodic = arena_[index].interval_ticks > 0;
            const TimerId id = make_id(index, arena_[index].generation);
            if (periodic) {
                // Periodic entry: re-arm first (absolute tick, continuing from the current tick after a stall) then fire —
                // cancel(id) inside the callback revokes the re-armed registered entry
                arena_[index].deadline_tick = std::max(
                    arena_[index].deadline_tick + arena_[index].interval_ticks, now_tick_ + 1);
                place(index);
            } else {
                arena_[index].live = false;
                --live_count_;
                garbage_.push_back(index);
            }
            if (periodic) {
                arena_[index].callback(id);
            } else {
                // One-shot entry: move the closure out before firing (recycling/reuse never touches captured state mid-execution)
                Callback cb = std::move(arena_[index].callback);
                cb(id);
            }
            ++fired;
        }
        index = next;
    }
    return fired;
}

void TimerWheel::drain_garbage() {
    for (std::uint32_t index : garbage_) {
        if (arena_[index].live) {
            continue; // Defensive: a recycled slot must not be live
        }
        arena_[index].callback = nullptr; // Release captured closure state
        free_list_.push_back(index);
    }
    garbage_.clear();
}

} // namespace apollo::base
