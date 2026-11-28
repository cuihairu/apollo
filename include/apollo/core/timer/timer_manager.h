#pragma once

#include "apollo/core/timer/timer.h"
#include <chrono>
#include <memory>
#include <vector>
#include <array>
#include <mutex>
#include <unordered_map>

namespace apollo {
namespace core {
namespace timer {

/**
 * @brief Timer description
 */
struct TimerDesc {
    TimerId       id         = INVALID_TIMER_ID;  ///< timer ID
    uint64_t      intervalMs = 0;                 ///< interval (milliseconds)
    uint32_t      repeat     = 0xFFFFFFFF;        ///< repeat count (0xFFFFFFFF = infinite)
    TimerFlag     flags      = TimerFlag::Infinite; ///< flags
    void*         userData   = nullptr;           ///< user data
    TimerCallback callback;                       ///< callback function
    ITimerCallback* interfaceCb = nullptr;        ///< interface callback

    TimerDesc() = default;

    TimerDesc(TimerId id, uint64_t interval, TimerCallback cb,
              uint32_t r = 0xFFFFFFFF, TimerFlag f = TimerFlag::Infinite)
        : id(id), intervalMs(interval), repeat(r), flags(f), callback(std::move(cb)) {}
};

/**
 * @brief Timing-wheel timer manager
 *
 * Uses a hierarchical timing-wheel algorithm for efficient timer management
 * - Time complexity: O(1) add/remove
 * - Space complexity: O(n), where n is the timer count
 *
 * Wheel structure:
 * - Level 1: 256 slots, 1ms per slot (covers 0-255ms)
 * - Level 2: 256 slots, 256ms per slot (covers 0-65535ms = ~65s)
 * - Level 3: 256 slots, 65536ms per slot (covers 0-16777215ms = ~4.6h)
 * - Level 4: 256 slots, 16777216ms per slot (covers 0-4294967295ms = ~49.7 days)
 */
class TimerManager {
public:
    /**
     * @brief Constructor
     *
     * @param resolutionMs timer resolution (milliseconds), default 1ms
     */
    explicit TimerManager(uint32_t resolutionMs = 1);

    /**
     * @brief Destructor
     */
    ~TimerManager();

    // Copy and move are disabled
    TimerManager(const TimerManager&) = delete;
    TimerManager& operator=(const TimerManager&) = delete;
    TimerManager(TimerManager&&) = delete;
    TimerManager& operator=(TimerManager&&) = delete;

    /**
     * @brief Set a timer (function callback)
     *
     * @param intervalMs interval (milliseconds)
     * @param callback callback function
     * @param repeat repeat count (0 = once, 0xFFFFFFFF = infinite)
     * @param userData user data
     * @return timer ID, or INVALID_TIMER_ID on failure
     */
    TimerId setTimer(uint64_t intervalMs, TimerCallback callback,
                     uint32_t repeat = 0xFFFFFFFF, void* userData = nullptr);

    /**
     * @brief Set a timer (interface callback)
     *
     * @param intervalMs interval (milliseconds)
     * @param callback interface callback
     * @param repeat repeat count (0 = once, 0xFFFFFFFF = infinite)
     * @param userData user data
     * @return timer ID, or INVALID_TIMER_ID on failure
     */
    TimerId setTimer(uint64_t intervalMs, ITimerCallback* callback,
                     uint32_t repeat = 0xFFFFFFFF, void* userData = nullptr);

    /**
     * @brief Set a timer with a specific ID
     *
     * @param timerId timer ID
     * @param intervalMs interval (milliseconds)
     * @param callback callback function
     * @param repeat repeat count (0 = once, 0xFFFFFFFF = infinite)
     * @return true on success
     */
    bool setTimer(TimerId timerId, uint64_t intervalMs, TimerCallback callback,
                  uint32_t repeat = 0xFFFFFFFF);

    /**
     * @brief Cancel a timer
     *
     * @param timerId timer ID
     * @return true on success
     */
    bool killTimer(TimerId timerId);

    /**
     * @brief Check whether a timer exists
     *
     * @param timerId timer ID
     * @return true if it exists
     */
    bool hasTimer(TimerId timerId) const;

    /**
     * @brief Get the timer count
     */
    size_t getTimerCount() const;

    /**
     * @brief Update timers (must be called periodically from the main loop)
     *
     * @param maxProcess maximum events to process this call (-1 = process all)
     * @return true while pending events remain
     */
    bool update(int maxProcess = -1);

    /**
     * @brief Get the current timestamp (milliseconds)
     */
    static uint64_t getCurrentTimeMs();

    /**
     * @brief Generate a new timer ID
     */
    static TimerId generateTimerId();

    /**
     * @brief Dump timer info (debugging)
     */
    std::string dumpInfo() const;

    /**
     * @brief Test-only: offset the internal monotonic clock (simulates a
     * host with high uptime); pass 0 to clear
     *
     * Test binaries only; offset is the millisecond offset relative to the
     * real clock.
     */
    static void set_clock_offset_for_test(int64_t offset_ms);

private:
    // Timing-wheel parameters
    static constexpr uint32_t WHEEL_SIZE = 256;         // slots per level
    static constexpr uint32_t WHEEL_BITS = 8;           // log2(WHEEL_SIZE)
    static constexpr uint32_t WHEEL_MASK = WHEEL_SIZE - 1;
    static constexpr uint32_t WHEEL_COUNT = 4;          // wheel levels
    static constexpr uint64_t MAX_INTERVAL = (1ULL << (WHEEL_BITS * WHEEL_COUNT)) - 1; // ~49 days

    // Timing-wheel slot arrays
    using Slot = std::vector<TimerId>;
    using Wheel = std::array<Slot, WHEEL_SIZE>;

    // Timer map
    using TimerMap = std::unordered_map<TimerId, TimerDesc>;

    uint32_t resolutionMs_;          ///< timer resolution
    uint64_t currentTime_;           ///< current time (relative to startup)
    // Must stay uint64 like currentTime_: processTick settles currentTime_ =
    // tickCount_; if this field were uint32, the first truncating tick
    // (uptime >= 2^32 ms ~ 49.71 days) collapses currentTime_ into the uint32
    // wrap domain and update()'s while (currentTime_ < nowTicks) never
    // terminates (root cause of TimerManagerTests hanging on long-lived,
    // never-rebooted CI ubuntu runners, 2026-11-28).
    uint64_t tickCount_;             ///< tick count (drives wheel rotation)
    bool started_ = false;           ///< first update() skips epoch backlog (no timers exist at construction; replaying the uptime backlog is meaningless and O(uptime_ms))
    TimerMap timers_;                ///< active timers
    std::vector<Wheel> wheels_;      ///< wheel array
    mutable std::mutex mutex_;       ///< guards timer operations

    /**
     * @brief Compute a timer's position in the timing wheel
     */
    struct WheelPosition {
        uint32_t level;      ///< wheel level
        uint32_t slot;       ///< slot index
        uint32_t ticks;      ///< ticks required
    };

    /**
     * @brief Compute the timing-wheel position
     */
    WheelPosition calculatePosition(uint64_t intervalMs) const;

    /**
     * @brief Add a timer to the timing wheel
     */
    void addToWheel(const TimerDesc& timer);

    /**
     * @brief Remove a timer from the timing wheel
     */
    void removeFromWheel(const TimerDesc& timer);

    /**
     * @brief Process one timing-wheel tick
     */
    void processTick();

    /**
     * @brief Process the timers in a single slot
     */
    size_t processSlot(uint32_t level, uint32_t slot);

    /**
     * @brief Cascade a timer down (from a higher wheel level to a lower one)
     */
    void cascadeTimer(uint32_t level);
};

/**
 * @brief Timer manager smart-pointer type
 */
using TimerManagerPtr = std::shared_ptr<TimerManager>;

} // namespace timer
} // namespace core
} // namespace apollo
