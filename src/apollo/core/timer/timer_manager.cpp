/**
 * @file timer_manager.cpp
 * @brief Hierarchical timing-wheel timer manager implementation
 */

#include "apollo/core/timer/timer_manager.h"
#include <chrono>
#include <atomic>
#include <sstream>
#include <iomanip>
#include <algorithm>

namespace apollo {
namespace core {
namespace timer {

//==============================================================================
// Helper functions
//==============================================================================

namespace {

/**
 * @brief Test clock offset (written by set_clock_offset_for_test, simulating a high-uptime host)
 */
std::atomic<int64_t> g_clockOffsetMs{0};

/**
 * @brief Get monotonic clock time (milliseconds)
 */
uint64_t getSteadyTimeMs() {
    auto now = std::chrono::steady_clock::now();
    auto duration = now.time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count() +
           static_cast<uint64_t>(g_clockOffsetMs.load(std::memory_order_relaxed));
}

/**
 * @brief Atomic timer ID generator
 */
std::atomic<uint64_t> g_nextTimerId{1};

} // anonymous namespace

//==============================================================================
// TimerManager implementation
//==============================================================================

TimerManager::TimerManager(uint32_t resolutionMs)
    : resolutionMs_(resolutionMs)
    , currentTime_(0)
    , tickCount_(0)
{
    wheels_.resize(WHEEL_COUNT);
    for (auto& wheel : wheels_) {
        wheel.fill(Slot{});
    }
}

TimerManager::~TimerManager() {
    std::lock_guard<std::mutex> lock(mutex_);
    timers_.clear();
}

TimerId TimerManager::setTimer(uint64_t intervalMs, TimerCallback callback,
                               uint32_t repeat, void* userData) {
    if (!callback || intervalMs == 0 || intervalMs > MAX_INTERVAL) {
        return INVALID_TIMER_ID;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    TimerId id = generateTimerId();
    TimerDesc desc(id, intervalMs, std::move(callback), repeat);
    desc.userData = userData;
    desc.repeat = (repeat == 0) ? 1 : repeat;  // 0 means execute once

    timers_[id] = std::move(desc);
    addToWheel(timers_[id]);

    return id;
}

TimerId TimerManager::setTimer(uint64_t intervalMs, ITimerCallback* callback,
                               uint32_t repeat, void* userData) {
    if (!callback || intervalMs == 0 || intervalMs > MAX_INTERVAL) {
        return INVALID_TIMER_ID;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    TimerId id = generateTimerId();
    TimerDesc desc;
    desc.id = id;
    desc.intervalMs = intervalMs;
    desc.interfaceCb = callback;
    desc.userData = userData;
    desc.repeat = (repeat == 0) ? 1 : repeat;
    desc.flags = TimerFlag::Infinite;

    timers_[id] = std::move(desc);
    addToWheel(timers_[id]);

    return id;
}

bool TimerManager::setTimer(TimerId timerId, uint64_t intervalMs, TimerCallback callback,
                            uint32_t repeat) {
    if (timerId == INVALID_TIMER_ID || !callback || intervalMs == 0) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    // Check whether it already exists
    auto it = timers_.find(timerId);
    if (it != timers_.end()) {
        removeFromWheel(it->second);
    }

    TimerDesc desc(timerId, intervalMs, std::move(callback),
                   (repeat == 0) ? 1 : repeat);
    timers_[timerId] = std::move(desc);
    addToWheel(timers_[timerId]);

    return true;
}

bool TimerManager::killTimer(TimerId timerId) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = timers_.find(timerId);
    if (it == timers_.end()) {
        return false;
    }

    removeFromWheel(it->second);
    timers_.erase(it);
    return true;
}

bool TimerManager::hasTimer(TimerId timerId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return timers_.find(timerId) != timers_.end();
}

size_t TimerManager::getTimerCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return timers_.size();
}

bool TimerManager::update(int maxProcess) {
    uint64_t now = getSteadyTimeMs();

    // Compute the number of ticks to process
    // Note: currentTime_ is relative time, measured in ticks
    uint64_t nowTicks = now / resolutionMs_;

    // First update(): no timers existed at construction, so jump straight to
    // the current tick -- replaying the epoch backlog (initial currentTime_ 0
    // makes nowTicks of the order of uptime_ms, which can reach 10^8+) would
    // be meaningless pure spinning. After the first call counting starts from
    // the current tick, so later updates only process the delta.
    if (!started_) {
        started_ = true;
        currentTime_ = nowTicks;
        tickCount_ = nowTicks;  // Same domain as currentTime_ (uint64), never truncate
        return false;
    }

    if (nowTicks <= currentTime_) {
        return false;  // No new ticks to process
    }

    int processed = 0;

    while (currentTime_ < nowTicks) {
        if (maxProcess > 0 && processed >= maxProcess) {
            return true;  // Processing limit reached
        }

        processTick();
        processed++;
    }

    return false;
}

uint64_t TimerManager::getCurrentTimeMs() {
    return getSteadyTimeMs();
}

void TimerManager::set_clock_offset_for_test(int64_t offset_ms) {
    g_clockOffsetMs.store(offset_ms, std::memory_order_relaxed);
}

TimerId TimerManager::generateTimerId() {
    return g_nextTimerId.fetch_add(1, std::memory_order_relaxed);
}

std::string TimerManager::dumpInfo() const {
    std::lock_guard<std::mutex> lock(mutex_);

    std::ostringstream oss;
    oss << "=== Timer Manager Info ===\n";
    oss << "Current tick: " << tickCount_ << "\n";
    oss << "Timer count: " << timers_.size() << "\n";
    oss << "Resolution: " << resolutionMs_ << "ms\n";

    oss << "\nActive timers:\n";
    for (const auto& pair : timers_) {
        const auto& timer = pair.second;
        oss << "  ID=" << timer.id
            << " interval=" << timer.intervalMs << "ms"
            << " repeat=" << timer.repeat
            << " callback=" << (timer.callback ? "func" : (timer.interfaceCb ? "interface" : "none"))
            << "\n";
    }

    return oss.str();
}

//==============================================================================
// Private methods
//==============================================================================

TimerManager::WheelPosition TimerManager::calculatePosition(uint64_t intervalMs) const {
    WheelPosition pos;
    pos.ticks = static_cast<uint32_t>((intervalMs + resolutionMs_ - 1) / resolutionMs_);

    uint32_t ticks = pos.ticks - 1;  // Convert to a 0-based index

    pos.level = 0;
    pos.slot = 0;

    // Determine the wheel level
    for (uint32_t i = 0; i < WHEEL_COUNT; ++i) {
        if ((ticks >> (i * WHEEL_BITS)) == 0) {
            pos.level = i;
            break;
        }
        pos.level = i;
    }

    // Compute the slot
    if (pos.level > 0) {
        uint32_t shift = (pos.level - 1) * WHEEL_BITS;
        pos.slot = (ticks >> shift) & WHEEL_MASK;
    } else {
        pos.slot = ticks & WHEEL_MASK;
    }

    return pos;
}

void TimerManager::addToWheel(const TimerDesc& timer) {
    auto pos = calculatePosition(timer.intervalMs);
    wheels_[pos.level][pos.slot].push_back(timer.id);
}

void TimerManager::removeFromWheel(const TimerDesc& timer) {
    // Because this is a hierarchical timing wheel, removal must search every
    // level. In practice the cost is small because deletions are infrequent.
    for (auto& wheel : wheels_) {
        for (auto& slot : wheel) {
            auto it = std::find(slot.begin(), slot.end(), timer.id);
            if (it != slot.end()) {
                slot.erase(it);
                return;
            }
        }
    }
}

void TimerManager::processTick() {
    tickCount_++;
    uint32_t slotIndex = tickCount_ & WHEEL_MASK;

    // Process the current slot of the first-level wheel
    processSlot(0, slotIndex);

    // Check whether cascading is needed
    // Whenever the low 8 bits are all zero, check the next higher level
    if (slotIndex == 0) {
        for (uint32_t level = 1; level < WHEEL_COUNT; ++level) {
            uint32_t checkIndex = (tickCount_ >> (level * WHEEL_BITS)) & WHEEL_MASK;
            if (checkIndex != 0) {
                break;
            }
            cascadeTimer(level);
        }
    }

    currentTime_ = tickCount_;
}

size_t TimerManager::processSlot(uint32_t level, uint32_t slot) {
    // Detach the whole bucket first (under lock) so schedule/cancel inside
    // callbacks cannot corrupt the bucket structure
    std::vector<TimerId> toProcess;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& timerIds = wheels_[level][slot];
        if (timerIds.empty()) {
            return 0;
        }
        toProcess.swap(timerIds);
    }

    size_t count = 0;
    for (TimerId timerId : toProcess) {
        // Copy out the callback parameters (under lock; copy only, never hold a
        // map reference across the callback window -- a killTimer inside the
        // callback could erase it and leave a dangling reference, audit P0#2).
        // TimerDesc is copied by value so no closure/interface pointer points
        // into the container while firing outside the lock.
        TimerDesc desc;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = timers_.find(timerId);
            if (it == timers_.end()) {
                continue;  // Timer was already deleted
            }
            desc = it->second;
        }

        // Fire outside the lock (following the modules/base TimerWheel
        // fire_slot pattern of leaving the lock; drop the old executeTimer
        // unlock/lock trick -- the old code unlocked a mutex it did not hold,
        // which is undefined behavior)
        try {
            if (desc.callback) {
                desc.callback(desc.id, desc.userData);
            } else if (desc.interfaceCb) {
                desc.interfaceCb->onTimer(desc.id);
            }
        } catch (...) {
            // Swallow callback exceptions so they cannot affect the timer system
        }
        count++;

        // After the callback, re-look up by id and advance repeat (under lock):
        // if the callback called killTimer(timerId) the entry is gone, so do not
        // re-insert (respect a callback's self-stop); otherwise decrement and
        // decide between re-insertion and termination based on repeat.
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = timers_.find(timerId);
        if (it == timers_.end()) {
            continue;
        }
        TimerDesc& timer = it->second;
        if (timer.repeat != 0xFFFFFFFF && timer.repeat > 0) {
            timer.repeat--;
        }
        if (timer.repeat == 0) {
            // One-shot timer or repeat count exhausted
            timers_.erase(it);
        } else {
            // Re-add to the timing wheel
            addToWheel(timer);
        }
    }

    return count;
}

void TimerManager::cascadeTimer(uint32_t level) {
    if (level >= WHEEL_COUNT) {
        return;
    }

    // Detach the whole bucket, then rearrange items one by one (under lock:
    // this also closes the race where concurrent setTimer/killTimer and
    // processTick both access wheels_/timers_, audit P0#2)
    std::vector<TimerId> toCascade;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        uint32_t slotIndex = (tickCount_ >> (level * WHEEL_BITS)) & WHEEL_MASK;
        auto& timerIds = wheels_[level][slotIndex];
        if (timerIds.empty()) {
            return;
        }
        toCascade.swap(timerIds);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    for (TimerId timerId : toCascade) {
        auto it = timers_.find(timerId);
        if (it == timers_.end()) {
            continue;
        }

        // Compute the new position in the lower-level wheel
        // Simplified here: just re-add directly
        // In reality the remaining time should be computed
        addToWheel(it->second);
    }
}

} // namespace timer
} // namespace core
} // namespace apollo
