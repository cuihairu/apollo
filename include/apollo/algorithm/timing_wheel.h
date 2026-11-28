/**
 * @file timing_wheel.h
 * @brief Hierarchical timing wheel implementation
 *
 * The timing wheel is an efficient timer data structure, especially well
 * suited for managing large numbers of timeout events. Compared with a
 * traditional priority queue, insertion and deletion on a timing wheel are
 * both O(1).
 *
 * Typical use cases:
 * - Skill cooldown management
 * - Buff/Debuff effect management
 * - Network connection timeouts
 * - Large numbers of short-lived timers
 *
 * References:
 * - "Hashed and Hierarchical Timing Wheels" by Varghese and Lauck
 * - The Linux kernel's timer implementation
 * - Lessons drawn from Kubernetes' heap-based implementation
 */

#pragma once

#include <cstdint>
#include <functional>
#include <vector>
#include <list>
#include <array>
#include <memory>
#include <atomic>
#include <mutex>
#include <chrono>

namespace apollo {
namespace utils {

//==============================================================================
// Timing wheel configuration
//==============================================================================

/**
 * @brief Timing wheel configuration
 */
struct TimingWheelConfig {
    int64_t tickMs = 10;           // timing wheel tick interval (milliseconds)
    size_t wheelSize = 512;         // number of slots per wheel
    size_t maxWheels = 5;           // maximum number of hierarchy levels
    bool enableStats = true;        // enable statistics
};

//==============================================================================
// Timer task interface
//==============================================================================

/**
 * @brief Timer task interface
 */
class ITimerTask {
public:
    virtual ~ITimerTask() = default;

    /**
     * @brief Run the task
     */
    virtual void run() = 0;

    /**
     * @brief Get the expiry time (milliseconds)
     */
    virtual int64_t getExpiryMs() const = 0;

    /**
     * @brief Whether the task has been cancelled
     */
    virtual bool isCancelled() const = 0;

    /**
     * @brief Cancel the task
     */
    virtual void cancel() = 0;
};

//==============================================================================
// Generic timer task implementation
//==============================================================================

/**
 * @brief Generic timer task
 */
class TimerTask : public ITimerTask {
public:
    using Callback = std::function<void()>;

    TimerTask(int64_t expiryMs, Callback callback)
        : expiryMs_(expiryMs)
        , callback_(std::move(callback))
        , cancelled_(false) {
    }

    void run() override {
        if (!cancelled_ && callback_) {
            callback_();
        }
    }

    int64_t getExpiryMs() const override {
        return expiryMs_;
    }

    bool isCancelled() const override {
        return cancelled_.load(std::memory_order_acquire);
    }

    void cancel() override {
        cancelled_.store(true, std::memory_order_release);
    }

    int64_t expiryMs_;
    Callback callback_;
    std::atomic<bool> cancelled_;
};

//==============================================================================
// Timer slot
//==============================================================================

/**
 * @brief Timer slot (holds tasks expiring at the same time point)
 */
using TimerSlot = std::list<std::shared_ptr<ITimerTask>>;

//==============================================================================
// Hierarchical timing wheel implementation
//==============================================================================

/**
 * @brief Hierarchical timing wheel
 *
 * Wheel structure:
 * - Each level has a fixed number of slots
 * - When a lower level's slots fill up, tasks overflow to higher levels
 * - As the pointer moves, higher-level tasks are demoted to lower levels
 *
 * Time complexity:
 * - Insertion: O(1)
 * - Deletion: O(1) (requires holding a reference to the task)
 * - Advancing: O(1) amortized
 */
class TimingWheel {
public:
    /**
     * @brief Constructor
     * @param config timing wheel configuration
     */
    explicit TimingWheel(const TimingWheelConfig& config = TimingWheelConfig{});

    ~TimingWheel() = default;

    /**
     * @brief Add a timer task
     * @param delayMs delay (milliseconds)
     * @param task the task
     * @return task ID (used for cancellation)
     */
    uint64_t add(int64_t delayMs, std::shared_ptr<ITimerTask> task);

    /**
     * @brief Add a callback task
     * @param delayMs delay (milliseconds)
     * @param callback callback function
     * @return task ID
     */
    uint64_t add(int64_t delayMs, std::function<void()> callback);

    /**
     * @brief Cancel a task
     * @param taskId task ID
     * @return whether it succeeded
     */
    bool cancel(uint64_t taskId);

    /**
     * @brief Advance time (usually called by the timer thread)
     * @param currentMs current time (milliseconds)
     * @return list of expired tasks
     */
    std::vector<std::shared_ptr<ITimerTask>> tick(int64_t currentMs);

    /**
     * @brief Get the next expiry time
     * @return millisecond timestamp; 0 means no tasks
     */
    int64_t getNextExpiry() const;

    /**
     * @brief Get the task count
     */
    size_t size() const { return taskCount_.load(std::memory_order_relaxed); }

    /**
     * @brief Whether it is empty
     */
    bool empty() const { return size() == 0; }

    /**
     * @brief Statistics
     */
    struct Stats {
        size_t totalTasks = 0;
        size_t activeTasks = 0;
        size_t expiredTasks = 0;
        size_t cancelledTasks = 0;
        size_t cascadeCount = 0;       // number of level demotions
        size_t currentWheelSize = 0;   // highest level currently in use
    };

    Stats getStats() const;

private:
    /**
     * @brief A single wheel level
     */
    class Wheel {
    public:
        explicit Wheel(size_t size, int64_t intervalMs)
            : slots_(size)
            , size_(size)
            , intervalMs_(intervalMs)
            , currentSlot_(0) {
        }

        size_t size() const { return size_; }
        int64_t intervalMs() const { return intervalMs_; }
        size_t currentSlot() const { return currentSlot_; }

        TimerSlot& getSlot(size_t index) {
            return slots_[index % size_];
        }

        const TimerSlot& getSlot(size_t index) const {
            return slots_[index % size_];
        }

        void advance() {
            currentSlot_ = (currentSlot_ + 1) % size_;
        }

        void clearSlot(size_t index) {
            slots_[index % size_].clear();
        }

    private:
        std::vector<TimerSlot> slots_;
        size_t size_;
        int64_t intervalMs_;  // time span represented by each slot
        size_t currentSlot_;
    };

    /**
     * @brief Task metadata (for tracking and cancellation)
     */
    struct TaskMeta {
        uint64_t id;
        std::shared_ptr<ITimerTask> task;
        size_t wheelIndex;
        size_t slotIndex;
    };

    void cascadeTasks(size_t wheelIndex);
    size_t calculateWheel(int64_t delayMs) const;
    size_t calculateSlot(size_t wheelIndex, int64_t delayMs) const;
    uint64_t generateTaskId();

    TimingWheelConfig config_;
    std::vector<std::unique_ptr<Wheel>> wheels_;

    std::atomic<uint64_t> nextTaskId_{1};
    std::atomic<size_t> taskCount_{0};

    mutable std::mutex tasksMutex_;
    std::unordered_map<uint64_t, TaskMeta> taskMetas_;

    mutable std::mutex statsMutex_;
    Stats stats_;

    int64_t lastTickMs_ = 0;
};

//==============================================================================
// Inline implementations
//==============================================================================

inline TimingWheel::TimingWheel(const TimingWheelConfig& config)
    : config_(config) {

    // Build the hierarchical wheels.
    // Level i's time span = tickMs * wheelSize ^ i
    int64_t intervalMs = config_.tickMs;
    for (size_t i = 0; i < config_.maxWheels; ++i) {
        wheels_.push_back(std::make_unique<Wheel>(config_.wheelSize, intervalMs));
        intervalMs *= config_.wheelSize;

        // Overflow guard
        if (intervalMs < 0) {
            break;
        }
    }

    lastTickMs_ = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

inline uint64_t TimingWheel::add(int64_t delayMs, std::shared_ptr<ITimerTask> task) {
    if (delayMs <= 0 || !task) {
        return 0;
    }

    uint64_t taskId = generateTaskId();

    std::lock_guard lock(tasksMutex_);

    size_t wheelIndex = calculateWheel(delayMs);
    if (wheelIndex >= wheels_.size()) {
        // Delay too long: place it in the largest wheel
        wheelIndex = wheels_.size() - 1;
    }

    size_t slotIndex = calculateSlot(wheelIndex, delayMs);

    // Add to the target slot
    wheels_[wheelIndex]->getSlot(slotIndex).push_back(task);

    // Record metadata
    TaskMeta meta;
    meta.id = taskId;
    meta.task = task;
    meta.wheelIndex = wheelIndex;
    meta.slotIndex = slotIndex;
    taskMetas_[taskId] = meta;

    taskCount_.fetch_add(1, std::memory_order_relaxed);

    if (config_.enableStats) {
        std::lock_guard statsLock(statsMutex_);
        stats_.totalTasks++;
        stats_.activeTasks = taskCount_.load(std::memory_order_relaxed);
        if (wheelIndex + 1 > stats_.currentWheelSize) {
            stats_.currentWheelSize = wheelIndex + 1;
        }
    }

    return taskId;
}

//==============================================================================
// Helper functions
//==============================================================================

namespace {
    inline int64_t getCurrentTimeMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }
}

inline uint64_t TimingWheel::add(int64_t delayMs, std::function<void()> callback) {
    auto task = std::make_shared<TimerTask>(
        getCurrentTimeMs() + delayMs,
        std::move(callback)
    );
    return add(delayMs, task);
}

inline bool TimingWheel::cancel(uint64_t taskId) {
    std::lock_guard lock(tasksMutex_);

    auto it = taskMetas_.find(taskId);
    if (it == taskMetas_.end()) {
        return false;
    }

    it->second.task->cancel();
    taskMetas_.erase(it);
    taskCount_.fetch_sub(1, std::memory_order_relaxed);

    if (config_.enableStats) {
        std::lock_guard statsLock(statsMutex_);
        stats_.cancelledTasks++;
        stats_.activeTasks = taskCount_.load(std::memory_order_relaxed);
    }

    return true;
}

inline std::vector<std::shared_ptr<ITimerTask>> TimingWheel::tick(int64_t currentMs) {
    std::vector<std::shared_ptr<ITimerTask>> expiredTasks;

    // Compute the number of elapsed ticks
    int64_t elapsedTicks = (currentMs - lastTickMs_) / config_.tickMs;
    if (elapsedTicks <= 0) {
        return expiredTasks;
    }

    // Tick the corresponding number of times
    for (int64_t i = 0; i < elapsedTicks && !wheels_.empty(); ++i) {
        // Advance the first level
        wheels_[0]->advance();

        // When the first level completes a full revolution, handle level demotion
        if (wheels_[0]->currentSlot() == 0) {
            cascadeTasks(0);
        }

        // Collect expired tasks
        TimerSlot& slot = wheels_[0]->getSlot(wheels_[0]->currentSlot());

        for (auto it = slot.begin(); it != slot.end(); ) {
            auto task = *it;

            if (!task->isCancelled()) {
                expiredTasks.push_back(task);

                if (config_.enableStats) {
                    std::lock_guard statsLock(statsMutex_);
                    stats_.expiredTasks++;
                }
            }

            // Clean up metadata
            // Note: a more elaborate lookup scheme is needed here
            ++it;
        }

        slot.clear();
    }

    lastTickMs_ += elapsedTicks * config_.tickMs;

    return expiredTasks;
}

inline int64_t TimingWheel::getNextExpiry() const {
    // Simplified implementation: return the time of the first non-empty slot
    std::lock_guard lock(tasksMutex_);

    if (taskCount_.load(std::memory_order_relaxed) == 0) {
        return 0;
    }

    // Scan the first level
    for (size_t i = 0; i < wheels_[0]->size(); ++i) {
        size_t slotIdx = (wheels_[0]->currentSlot() + i) % wheels_[0]->size();
        if (!wheels_[0]->getSlot(slotIdx).empty()) {
            return lastTickMs_ + i * config_.tickMs;
        }
    }

    return lastTickMs_ + wheels_[0]->size() * config_.tickMs;
}

inline TimingWheel::Stats TimingWheel::getStats() const {
    std::lock_guard lock(statsMutex_);
    return stats_;
}

inline void TimingWheel::cascadeTasks(size_t wheelIndex) {
    if (wheelIndex + 1 >= wheels_.size()) {
        return;
    }

    size_t nextWheelIndex = wheelIndex + 1;
    wheels_[nextWheelIndex]->advance();

    // When the next level also completes a revolution, keep cascading
    if (wheels_[nextWheelIndex]->currentSlot() == 0) {
        cascadeTasks(nextWheelIndex);
    }

    // Move the next level's current-slot tasks down into the current level
    TimerSlot& sourceSlot = wheels_[nextWheelIndex]->getSlot(
        wheels_[nextWheelIndex]->currentSlot());

    for (auto& task : sourceSlot) {
        if (!task->isCancelled()) {
            // Recompute which slot of the current level this task belongs in
            int64_t remainingMs = task->getExpiryMs() - lastTickMs_;
            size_t targetSlot = (remainingMs / wheels_[wheelIndex]->intervalMs())
                                % wheels_[wheelIndex]->size();

            wheels_[wheelIndex]->getSlot(targetSlot).push_back(task);

            if (config_.enableStats) {
                std::lock_guard statsLock(statsMutex_);
                stats_.cascadeCount++;
            }
        }
    }

    sourceSlot.clear();
}

inline size_t TimingWheel::calculateWheel(int64_t delayMs) const {
    size_t wheel = 0;
    int64_t maxDelay = config_.tickMs * config_.wheelSize;

    while (delayMs > maxDelay && wheel < wheels_.size() - 1) {
        wheel++;
        maxDelay *= config_.wheelSize;
    }

    return wheel;
}

inline size_t TimingWheel::calculateSlot(size_t wheelIndex, int64_t delayMs) const {
    // Compute the slot index within this level
    int64_t baseInterval = config_.tickMs;
    for (size_t i = 0; i < wheelIndex; ++i) {
        baseInterval *= config_.wheelSize;
    }

    return static_cast<size_t>((delayMs / baseInterval) % config_.wheelSize);
}

inline uint64_t TimingWheel::generateTaskId() {
    return nextTaskId_.fetch_add(1, std::memory_order_relaxed);
}

} // namespace utils
} // namespace apollo
