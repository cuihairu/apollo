/**
 * @file skill_system_demo.cpp
 * @brief Skill system demo - using a timing wheel and a min-heap
 *
 * What this demo shows:
 * 1. Timing wheel managing skill cooldowns
 * 2. Min-heap managing skill cast priority
 * 3. Object pool reusing skill event objects
 * 4. Buff/Debuff effect management
 */

#include "apollo/algorithm/timing_wheel.h"
#include "apollo/algorithm/min_heap.h"
#include "apollo/algorithm/object_pool.h"

#include <iostream>
#include <string>
#include <thread>
#include <chrono>
#include <unordered_map>

using namespace apollo::utils;

//==============================================================================
// Skill definitions
//==============================================================================

/**
 * @brief Skill types
 */
enum class SkillType {
    Active,      // Active skill
    Passive,     // Passive skill
    Channeling,  // Channeled skill
    Toggle       // Toggle skill
};

/**
 * @brief Skill priority (used for min-heap ordering)
 */
enum class SkillPriority {
    Low = 0,
    Normal = 1,
    High = 2,
    Ultimate = 3
};

/**
 * @brief Skill definition
 */
struct Skill {
    uint32_t id;              // Skill ID
    std::string name;         // Skill name
    SkillType type;           // Skill type
    int32_t cooldownMs;       // Cooldown time (milliseconds)
    SkillPriority priority;   // Cast priority
    uint32_t manaCost;        // Mana cost

    // Runtime state
    int64_t lastCastTime = 0; // Last cast time
    bool isReady = true;      // Whether the skill is ready
};

//==============================================================================
// Skill events (reused through the object pool)
//==============================================================================

/**
 * @brief Skill event (scheduled task)
 */
struct SkillEvent {
    uint64_t playerId;
    uint32_t skillId;
    int64_t triggerTime;
    bool isCancelled = false;

    void reset() {
        playerId = 0;
        skillId = 0;
        triggerTime = 0;
        isCancelled = false;
    }
};

//==============================================================================
// Buff/Debuff system
//==============================================================================

/**
 * @brief Effect types
 */
enum class BuffType {
    Buff,      // Beneficial effect
    Debuff,    // Harmful effect
    Control    // Control effect
};

/**
 * @brief Buff definition
 */
struct Buff {
    uint32_t id;
    std::string name;
    BuffType type;
    int32_t durationMs;    // Duration
    int32_t tickIntervalMs; // Tick interval (for DoT effects)

    // Effect parameters
    int32_t value;         // Magnitude (e.g. attack power bonus)
    bool stackable;        // Whether stacks are allowed
    int32_t maxStacks;     // Maximum number of stacks

    // Runtime state
    int32_t currentStacks = 1;
    int64_t applyTime;
    int64_t lastTickTime;
};

/**
 * @brief Buff scheduled task
 */
class BuffTimer : public ITimerTask {
public:
    BuffTimer(uint64_t playerId, const Buff& buff, std::function<void(const Buff&)> onTick)
        : playerId_(playerId)
        , buff_(buff)
        , onTick_(std::move(onTick))
        , cancelled_(false) {

        expiryMs_ = getCurrentTimeMs() + buff_.durationMs;
    }

    void run() override {
        if (!cancelled_) {
            if (onTick_) {
                onTick_(buff_);
            }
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

    const Buff& buff() const { return buff_; }
    uint64_t playerId() const { return playerId_; }

private:
    static int64_t getCurrentTimeMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    uint64_t playerId_;
    Buff buff_;
    std::function<void(const Buff&)> onTick_;
    std::atomic<bool> cancelled_;
    int64_t expiryMs_;
};

//==============================================================================
// Skill system (cooldowns managed by a timing wheel)
//==============================================================================

/**
 * @brief Skill system
 *
 * Managed with a timing wheel:
 * - Skill cooldowns
 * - Channeled skill durations
 * - Buff effect durations
 */
class SkillSystem {
public:
    explicit SkillSystem(uint64_t playerId)
        : playerId_(playerId)
        , cooldownWheel_({10, 512, 4})  // 10ms tick, 512 slots, 4 wheels
        , buffWheel_({100, 256, 5})      // 100ms tick for Buffs
        , nextCastId_(1) {

        // Initialize the skill pool
        initSkills();

        // Start the processing thread
        running_ = true;
        tickThread_ = std::thread([this]() { tickLoop(); });
    }

    ~SkillSystem() {
        running_ = false;
        if (tickThread_.joinable()) {
            tickThread_.join();
        }
    }

    /**
     * @brief Cast a skill
     * @return Whether the cast succeeded
     */
    bool castSkill(uint32_t skillId) {
        auto it = skills_.find(skillId);
        if (it == skills_.end()) {
            std::cout << "[SkillSystem] Skill " << skillId << " not found\n";
            return false;
        }

        Skill& skill = it->second;

        // Check the cooldown
        if (!skill.isReady) {
            int64_t remainingMs = skill.cooldownMs -
                (getCurrentTimeMs() - skill.lastCastTime);
            std::cout << "[SkillSystem] Skill " << skill.name
                      << " is on cooldown (" << remainingMs << "ms remaining)\n";
            return false;
        }

        // Execute the skill effects
        executeSkill(skill);

        // Update the cooldown
        skill.lastCastTime = getCurrentTimeMs();
        skill.isReady = false;

        // Add a cooldown timer
        cooldownWheel_.add(skill.cooldownMs, [this, skillId]() {
            onCooldownReady(skillId);
        });

        return true;
    }

    /**
     * @brief Add a Buff
     */
    void addBuff(const Buff& buff) {
        uint64_t buffId = nextBuffId_++;

        // Create the Buff timer
        auto timer = std::make_shared<BuffTimer>(
            playerId_,
            buff,
            [this, buffId](const Buff& b) {
                onBuffExpire(buffId, b);
            }
        );

        buffWheel_.add(buff.durationMs, timer);

        activeBuffs_[buffId] = {
            .buff = buff,
            .timer = timer,
            .applyTime = getCurrentTimeMs()
        };

        std::cout << "[SkillSystem] Buff " << buff.name << " added to player "
                  << playerId_ << " (" << buff.durationMs << "ms)\n";
    }

    /**
     * @brief Remove a Buff
     */
    void removeBuff(uint32_t buffId) {
        auto it = activeBuffs_.find(buffId);
        if (it != activeBuffs_.end()) {
            it->second.timer->cancel();
            activeBuffs_.erase(it);
            std::cout << "[SkillSystem] Buff " << buffId << " removed\n";
        }
    }

    /**
     * @brief Print skill status
     */
    void printSkillStatus() const {
        std::cout << "\n=== Skill Status ===\n";

        for (const auto& [id, skill] : skills_) {
            std::cout << "  " << skill.name << " (ID:" << id << "): ";

            if (skill.isReady) {
                std::cout << "READY";
            } else {
                int64_t remainingMs = skill.cooldownMs -
                    (getCurrentTimeMs() - skill.lastCastTime);
                std::cout << "CD (" << remainingMs << "ms)";
            }

            std::cout << "\n";
        }

        std::cout << "\n=== Active Buffs ===\n";
        for (const auto& [id, data] : activeBuffs_) {
            int64_t remainingMs = data.buff.durationMs -
                (getCurrentTimeMs() - data.applyTime);
            std::cout << "  " << data.buff.name << " (" << remainingMs << "ms remaining)\n";
        }

        std::cout << "\n";
    }

    /**
     * @brief Print statistics
     */
    void printStats() const {
        std::cout << "\n=== Statistics ===\n";
        std::cout << "Cooldown Wheel: " << cooldownWheel_.size() << " tasks\n";
        std::cout << "Buff Wheel: " << buffWheel_.size() << " buffs\n";
        std::cout << "===================\n\n";
    }

private:
    /**
     * @brief Initialize the skill list
     */
    void initSkills() {
        skills_ = {
            {1, {1, "Fireball", SkillType::Active, 5000, SkillPriority::Normal, 50}},
            {2, {2, "Ice Lance", SkillType::Active, 3000, SkillPriority::High, 30}},
            {3, {3, "Heal", SkillType::Active, 10000, SkillPriority::High, 80}},
            {4, {4, "Lightning Bolt", SkillType::Active, 2000, SkillPriority::Normal, 25}},
            {5, {5, "Meteor", SkillType::Active, 60000, SkillPriority::Ultimate, 200}},
            {6, {6, "Auto Attack", SkillType::Active, 1000, SkillPriority::Low, 0}},
        };
    }

    /**
     * @brief Execute a skill's effects
     */
    void executeSkill(Skill& skill) {
        uint64_t castId = nextCastId_++;

        std::cout << "[SkillSystem] Player " << playerId_
                  << " casts " << skill.name
                  << " (Cast ID: " << castId << ")\n";

        // Special handling for channeled skills
        if (skill.type == SkillType::Channeling) {
            // Add a channel-completion timer
            // cooldownWheel_.add(2000, [this, skillId]() {
            //     onChannelingComplete(skillId);
            // });
        }

        // On-hit effects can be applied immediately
        applySkillEffect(skill);
    }

    /**
     * @brief Apply a skill's effects
     */
    void applySkillEffect(Skill& skill) {
        std::cout << "  -> Effect applied: " << skill.name << "\n";

        // Some skills apply an additional Buff
        if (skill.id == 1) {  // Fireball
            Buff burn;
            burn.id = 101;
            burn.name = "Burn";
            burn.type = BuffType::Debuff;
            burn.durationMs = 5000;
            burn.tickIntervalMs = 1000;
            burn.value = 100;
            burn.stackable = true;
            burn.maxStacks = 3;

            addBuff(burn);
        } else if (skill.id == 2) {  // Ice Lance
            Buff slow;
            slow.id = 102;
            slow.name = "Slowed";
            slow.type = BuffType::Debuff;
            slow.durationMs = 3000;
            slow.value = 30;  // 30% slow

            addBuff(slow);
        }
    }

    /**
     * @brief Cooldown-ready callback
     */
    void onCooldownReady(uint32_t skillId) {
        auto it = skills_.find(skillId);
        if (it != skills_.end()) {
            it->second.isReady = true;
            std::cout << "[SkillSystem] Skill " << it->second.name << " is now READY\n";
        }
    }

    /**
     * @brief Buff-expiration callback
     */
    void onBuffExpire(uint64_t buffId, const Buff& buff) {
        auto it = activeBuffs_.find(buffId);
        if (it != activeBuffs_.end()) {
            std::cout << "[SkillSystem] Buff " << buff.name << " expired\n";
            activeBuffs_.erase(it);
        }
    }

    /**
     * @brief Timing-wheel processing loop
     */
    void tickLoop() {
        int64_t lastTick = getCurrentTimeMs();

        while (running_) {
            int64_t now = getCurrentTimeMs();

            // Process the cooldown timing wheel
            auto cooldownTasks = cooldownWheel_.tick(now);
            for (auto& task : cooldownTasks) {
                task->run();
            }

            // Process the Buff timing wheel
            auto buffTasks = buffWheel_.tick(now);
            for (auto& task : buffTasks) {
                task->run();
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    static int64_t getCurrentTimeMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    uint64_t playerId_;
    TimingWheel cooldownWheel_;
    TimingWheel buffWheel_;

    std::unordered_map<uint32_t, Skill> skills_;
    std::unordered_map<uint32_t, Buff> buffs_;
    std::unordered_map<uint64_t, BuffTimer> buffTimers_;

    struct ActiveBuff {
        Buff buff;
        std::shared_ptr<BuffTimer> timer;
        int64_t applyTime;
    };
    std::unordered_map<uint64_t, ActiveBuff> activeBuffs_;

    std::atomic<uint64_t> nextBuffId_{1};
    std::atomic<uint64_t> nextCastId_{1};

    std::thread tickThread_;
    std::atomic<bool> running_{false};
};

//==============================================================================
// Skill priority queue (using a min-heap)
//==============================================================================

/**
 * @brief Skill cast request (for the priority queue)
 */
struct CastRequest {
    uint64_t playerId;
    uint32_t skillId;
    SkillPriority priority;
    int64_t requestTime;

    // Comparison for the min-heap: highest priority at the top
    bool operator<(const CastRequest& other) const {
        if (priority != other.priority) {
            return static_cast<int>(priority) > static_cast<int>(other.priority);
        }
        return requestTime > other.requestTime;  // Same priority: earlier request first
    }
};

/**
 * @brief Skill scheduler (using a min-heap)
 */
class SkillScheduler {
public:
    SkillScheduler() = default;

    /**
     * @brief Add a cast request
     */
    void addCastRequest(const CastRequest& request) {
        requestHeap_.push(request);
    }

    /**
     * @brief Process the next request
     */
    bool processNext() {
        if (requestHeap_.empty()) {
            return false;
        }

        CastRequest request = requestHeap_.pop();

        std::cout << "[Scheduler] Processing cast request: "
                  << "Player " << request.playerId
                  << ", Skill " << request.skillId
                  << ", Priority " << static_cast<int>(request.priority)
                  << "\n";

        // This is where SkillSystem::castSkill() would be called
        return true;
    }

    /**
     * @brief Process all requests
     */
    void processAll() {
        while (!requestHeap_.empty()) {
            processNext();
        }
    }

    /**
     * @brief Cancel all requests from a player
     */
    void cancelPlayerRequests(uint64_t playerId) {
        // Need to walk the heap and remove entries (a real implementation may need a faster approach)
        std::vector<CastRequest> remaining;

        while (!requestHeap_.empty()) {
            CastRequest req = requestHeap_.pop();
            if (req.playerId != playerId) {
                remaining.push_back(req);
            }
        }

        for (const auto& req : remaining) {
            requestHeap_.push(req);
        }
    }

    size_t pendingCount() const {
        return requestHeap_.size();
    }

private:
    MinHeap<CastRequest> requestHeap_;
};

//==============================================================================
// Object-pool example (reusing skill events)
//==============================================================================

/**
 * @brief Skill event manager (using an object pool)
 */
class SkillEventManager {
public:
    SkillEventManager() : eventPool_(ObjectPoolConfig{16, 1000, 2, false, true}) {}

    /**
     * @brief Create an event
     */
    std::shared_ptr<SkillEvent> createEvent(uint64_t playerId, uint32_t skillId) {
        // Take one from the object pool
        SkillEvent* raw = eventPool_.allocate();

        if (!raw) {
            // Pool is full; create a new object
            return std::make_shared<SkillEvent>(SkillEvent{playerId, skillId, getCurrentTimeMs()});
        }

        raw->playerId = playerId;
        raw->skillId = skillId;
        raw->triggerTime = getCurrentTimeMs();
        raw->isCancelled = false;

        // Use a custom deleter to return it to the pool
        return std::shared_ptr<SkillEvent>(raw, [this](SkillEvent* ptr) {
            eventPool_.deallocate(ptr);
        });
    }

    void printStats() const {
        auto stats = eventPool_.getStats();
        std::cout << "[EventPool] Total: " << stats.totalAllocated
                  << ", Free: " << stats.currentlyFree
                  << ", In Use: " << stats.currentlyInUse
                  << ", Hit Rate: " << (stats.hitRate * 100) << "%\n";
    }

private:
    static int64_t getCurrentTimeMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    ObjectPool<SkillEvent, false> eventPool_;
};

//==============================================================================
// Main function
//==============================================================================

int main() {
    std::cout << "========================================\n";
    std::cout << "    Skill System Demo\n";
    std::cout << "========================================\n\n";

    // Create the skill system
    SkillSystem skillSystem(1001);  // Player ID = 1001

    // Create the scheduler
    SkillScheduler scheduler;

    // Create the event manager
    SkillEventManager eventManager;

    //==========================================================================
    // Example 1: skill casting and cooldowns
    //==========================================================================

    std::cout << "\n--- Test 1: Skill Casting ---\n";

    skillSystem.castSkill(1);  // Fireball (5s CD)
    skillSystem.castSkill(2);  // Ice Lance (3s CD)
    skillSystem.castSkill(3);  // Heal (10s CD)

    skillSystem.printSkillStatus();

    // Try to cast while still on cooldown
    std::cout << "\nTrying to cast Fireball again...\n";
    skillSystem.castSkill(1);

    // Wait for the cooldown
    std::this_thread::sleep_for(std::chrono::seconds(4));
    skillSystem.printSkillStatus();

    std::this_thread::sleep_for(std::chrono::seconds(2));
    skillSystem.printSkillStatus();

    //==========================================================================
    // Example 2: priority queue
    //==========================================================================

    std::cout << "\n--- Test 2: Priority Queue ---\n";

    scheduler.addCastRequest({1001, 6, SkillPriority::Low, getCurrentTimeMs()});      // Auto Attack
    scheduler.addCastRequest({1001, 5, SkillPriority::Ultimate, getCurrentTimeMs()}); // Meteor
    scheduler.addCastRequest({1001, 1, SkillPriority::Normal, getCurrentTimeMs()});   // Fireball

    std::cout << "Processing " << scheduler.pendingCount() << " requests...\n";
    scheduler.processAll();

    //==========================================================================
    // Example 3: Buff system
    //==========================================================================

    std::cout << "\n--- Test 3: Buff System ---\n";

    Buff poison;
    poison.id = 201;
    poison.name = "Poison";
    poison.type = BuffType::Debuff;
    poison.durationMs = 8000;
    poison.value = 50;

    skillSystem.addBuff(poison);
    skillSystem.printSkillStatus();

    std::this_thread::sleep_for(std::chrono::seconds(5));
    skillSystem.printSkillStatus();

    std::this_thread::sleep_for(std::chrono::seconds(4));
    skillSystem.printSkillStatus();

    //==========================================================================
    // Example 4: object pool
    //==========================================================================

    std::cout << "\n--- Test 4: Object Pool ---\n";

    {
        auto event1 = eventManager.createEvent(1001, 1);
        auto event2 = eventManager.createEvent(1001, 2);
        auto event3 = eventManager.createEvent(1001, 3);

        eventManager.printStats();
    }

    // Events leave scope and are returned automatically
    eventManager.printStats();

    //==========================================================================
    // Statistics
    //==========================================================================

    skillSystem.printStats();

    std::cout << "\n========================================\n";
    std::cout << "    Demo Complete\n";
    std::cout << "========================================\n";

    return 0;
}

int64_t getCurrentTimeMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
