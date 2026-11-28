/**
 * @file random.h
 * @brief Game-oriented random number generators
 *
 * Typical use cases:
 * - Random draws (probability control)
 * - Loot rolls (weighted random)
 * - Critical-hit rolls
 * - Random event triggers
 * - Procedural map generation
 *
 * Features:
 * - Seed control (reproducible)
 * - High performance (faster than std::rand())
 * - Thread safety
 * - Multiple distributions
 * - Weighted random sampling
 */

#pragma once

#include <cstdint>
#include <vector>
#include <algorithm>
#include <random>
#include <functional>
#include <unordered_map>
#include <limits>

namespace apollo {
namespace algorithm {

//==============================================================================
// Fast random number generator (XorShift 128+)
//==============================================================================

/**
 * @brief XorShift 128+ random number generator
 *
 * Characteristics:
 * - Period: 2^128 - 1
 * - Speed: very fast (plain bit operations)
 * - State: 128 bits
 * - Quality: passes the BigCrush test suite
 *
 * Fits game scenarios that:
 * - Do not need cryptographically secure randomness
 * - Need high performance
 * - Need reproducible results (via the seed)
 */
class XorShift128Plus {
public:
    using result_type = uint64_t;

    /**
     * @brief Constructor (fixed default seed)
     */
    XorShift128Plus() {
        seed(12345);
    }

    /**
     * @brief Constructor (explicit seed)
     */
    explicit XorShift128Plus(uint64_t seed) {
        this->seed(seed);
    }

    /**
     * @brief Set the seed
     */
    void seed(uint64_t value) {
        state_[0] = value;
        state_[1] = value + 0x9e3779b97f4a7c15;

        // Ensure the state is non-zero
        if (state_[0] == 0) state_[0] = 1;
        if (state_[1] == 0) state_[1] = 1;
    }

    /**
     * @brief Generate a random number
     */
    uint64_t operator()() {
        uint64_t x = state_[0];
        uint64_t const y = state_[1];

        state_[0] = y;
        x ^= x << 23;
        state_[1] = x ^ y ^ (x >> 17) ^ (y >> 26);

        return state_[1] + y;
    }

    /**
     * @brief Generate a random number in [0, max] (inclusive)
     */
    uint64_t range(uint64_t max) {
        if (max == 0) return 0;
        return (*this)() % (max + 1);
    }

    /**
     * @brief Generate a random number in [min, max]
     */
    uint64_t range(uint64_t min, uint64_t max) {
        if (max <= min) return min;
        return min + range(max - min);
    }

    /**
     * @brief Generate a floating-point value in [0.0, 1.0]
     */
    double nextDouble() {
        return static_cast<double>((*this)()) /
               static_cast<double>(std::numeric_limits<uint64_t>::max());
    }

    /**
     * @brief Generate a floating-point value in [0.0f, 1.0f]
     */
    float nextFloat() {
        return static_cast<float>((*this)()) /
               static_cast<float>(std::numeric_limits<uint64_t>::max());
    }

    /**
     * @brief Minimum value
     */
    static constexpr uint64_t min() {
        return 0;
    }

    /**
     * @brief Maximum value
     */
    static constexpr uint64_t max() {
        return std::numeric_limits<uint64_t>::max();
    }

private:
    uint64_t state_[2];
};

//==============================================================================
// Thread-local random number generator
//==============================================================================

/**
 * @brief Thread-local RNG (lock-free, high performance)
 */
class ThreadLocalRng {
public:
    using result_type = uint64_t;

    uint64_t operator()() {
        return rng_();  // Thread-local instance
    }

    uint64_t range(uint64_t max) {
        return rng_.range(max);
    }

    uint64_t range(uint64_t min, uint64_t max) {
        return rng_.range(min, max);
    }

    double nextDouble() {
        return rng_.nextDouble();
    }

    float nextFloat() {
        return rng_.nextFloat();
    }

private:
    static thread_local XorShift128Plus rng_;
};

inline thread_local XorShift128Plus ThreadLocalRng::rng_;

//==============================================================================
// Probability distribution utilities
//==============================================================================

/**
 * @brief Probability distribution helper class
 */
class Random {
public:
    //==========================================================================
    // Basic random values
    //==========================================================================

    /**
     * @brief Generate a random integer in [min, max]
     */
    static int32_t range(int32_t min, int32_t max) {
        static thread_local XorShift128Plus rng;
        return static_cast<int32_t>(rng.range(min, max));
    }

    /**
     * @brief Generate a random float in [min, max]
     */
    static double range(double min, double max) {
        static thread_local XorShift128Plus rng;
        return min + (max - min) * rng.nextDouble();
    }

    /**
     * @brief Generate a random boolean (given probability of true)
     */
    static bool boolean(double probability = 0.5) {
        static thread_local XorShift128Plus rng;
        return rng.nextDouble() < probability;
    }

    //==========================================================================
    // Common distributions
    //==========================================================================

    /**
     * @brief Uniformly distributed integer
     */
    static int32_t uniformInt(int32_t min, int32_t max) {
        return range(min, max);
    }

    /**
     * @brief Uniformly distributed float
     */
    static double uniform(double min, double max) {
        return range(min, max);
    }

    /**
     * @brief Normal (Gaussian) distribution
     * @param mean Mean
     * @param stddev Standard deviation
     */
    static double normal(double mean = 0.0, double stddev = 1.0) {
        // Box-Muller transform
        static thread_local XorShift128Plus rng;
        static thread_local bool hasSpare = false;
        static thread_local double spare;

        if (hasSpare) {
            hasSpare = false;
            return spare * stddev + mean;
        }

        double u, v, s;
        do {
            u = rng.nextDouble() * 2.0 - 1.0;
            v = rng.nextDouble() * 2.0 - 1.0;
            s = u * u + v * v;
        } while (s >= 1.0 || s == 0.0);

        s = std::sqrt(-2.0 * std::log(s) / s);
        spare = v * s;
        hasSpare = true;

        return mean + stddev * u * s;
    }

    /**
     * @brief Exponential distribution
     * @param lambda Rate parameter
     */
    static double exponential(double lambda = 1.0) {
        static thread_local XorShift128Plus rng;
        return -std::log(1.0 - rng.nextDouble()) / lambda;
    }

    /**
     * @brief Poisson distribution
     * @param lambda Mean arrival rate
     */
    static int32_t poisson(double lambda = 1.0) {
        if (lambda <= 0.0) {
            return 0;
        }

        // Use Knuth's algorithm
        static thread_local XorShift128Plus rng;

        int32_t k = 0;
        double p = std::exp(-lambda);
        double sum = p;

        double u = rng.nextDouble();
        while (u > sum) {
            ++k;
            p *= lambda / k;
            sum += p;
        }

        return k;
    }

    //==========================================================================
    // Game-specific distributions
    //==========================================================================

    /**
     * @brief Critical-hit check
     * @param critRate Critical-hit rate (0.0 - 1.0)
     * @return Whether the hit is critical
     */
    static bool crit(double critRate) {
        return boolean(critRate);
    }

    /**
     * @brief Random critical-hit multiplier
     * @param minMult Minimum multiplier
     * @param maxMult Maximum multiplier
     */
    static double critMultiplier(double minMult = 1.5, double maxMult = 2.0) {
        return uniform(minMult, maxMult);
    }

    /**
     * @brief Damage variance (plus/minus a percentage)
     * @param baseDamage Base damage
     * @param variance Variance ratio (0.1 = plus/minus 10%)
     */
    static int32_t damageVariance(int32_t baseDamage, double variance = 0.1) {
        double factor = 1.0 + uniform(-variance, variance);
        return static_cast<int32_t>(baseDamage * factor);
    }

    /**
     * @brief Skill hit check
     * @param hitRate Hit rate (0.0 - 1.0)
     * @return Whether the skill hits
     */
    static bool hitCheck(double hitRate) {
        return boolean(hitRate);
    }

    /**
     * @brief Evasion check
     * @param evasionRate Evasion rate (0.0 - 1.0)
     * @return Whether the attack is evaded
     */
    static bool evasionCheck(double evasionRate) {
        return boolean(evasionRate);
    }

    //==========================================================================
    // Collection operations
    //==========================================================================

    /**
     * @brief Shuffle an array randomly
     */
    template<typename T>
    static void shuffle(std::vector<T>& vec) {
        static thread_local XorShift128Plus rng;

        for (size_t i = vec.size() - 1; i > 0; --i) {
            size_t j = static_cast<size_t>(rng.range(0, static_cast<uint64_t>(i)));
            std::swap(vec[i], vec[j]);
        }
    }

    /**
     * @brief Pick a random element
     */
    template<typename T>
    static const T& choose(const std::vector<T>& vec) {
        if (vec.empty()) {
            throw std::out_of_range("Random::choose() - empty vector");
        }
        static thread_local XorShift128Plus rng;
        return vec[static_cast<size_t>(rng.range(0, static_cast<uint64_t>(vec.size() - 1)))];
    }

    /**
     * @brief Sample N distinct elements at random
     */
    template<typename T>
    static std::vector<T> sample(const std::vector<T>& vec, size_t n) {
        if (n > vec.size()) {
            n = vec.size();
        }

        std::vector<T> result(vec);
        shuffle(result);
        result.resize(n);
        return result;
    }

    //==========================================================================
    // Weighted random
    //==========================================================================

    /**
     * @brief Weighted item
     */
    template<typename T>
    struct WeightedItem {
        T item;
        uint64_t weight;

        WeightedItem() : weight(0) {}
        WeightedItem(const T& i, uint64_t w) : item(i), weight(w) {}
        WeightedItem(T&& i, uint64_t w) : item(std::move(i)), weight(w) {}
    };

    /**
     * @brief Pick an item at random by weight
     * @param items List of weighted items
     * @return The selected item
     */
    template<typename T>
    static const T& weightedChoice(const std::vector<WeightedItem<T>>& items) {
        if (items.empty()) {
            throw std::out_of_range("Random::weightedChoice() - empty items");
        }

        uint64_t totalWeight = 0;
        for (const auto& item : items) {
            totalWeight += item.weight;
        }

        if (totalWeight == 0) {
            return items[0].item;
        }

        static thread_local XorShift128Plus rng;
        uint64_t random = rng.range(totalWeight - 1);

        uint64_t sum = 0;
        for (const auto& item : items) {
            sum += item.weight;
            if (random < sum) {
                return item.item;
            }
        }

        return items.back().item;
    }

    /**
     * @brief Simplified weighted choice (using two separate vectors)
     */
    template<typename T>
    static const T& weightedChoice(const std::vector<T>& items, const std::vector<uint64_t>& weights) {
        if (items.empty() || items.size() != weights.size()) {
            throw std::out_of_range("Random::weightedChoice() - invalid input");
        }

        uint64_t totalWeight = 0;
        for (uint64_t w : weights) {
            totalWeight += w;
        }

        if (totalWeight == 0) {
            return items[0];
        }

        static thread_local XorShift128Plus rng;
        uint64_t random = rng.range(totalWeight - 1);

        uint64_t sum = 0;
        for (size_t i = 0; i < items.size(); ++i) {
            sum += weights[i];
            if (random < sum) {
                return items[i];
            }
        }

        return items.back();
    }

    /**
     * @brief Sample N distinct items at random by weight
     */
    template<typename T>
    static std::vector<T> weightedSample(
            const std::vector<WeightedItem<T>>& items,
            size_t n) {

        if (items.empty() || n == 0) {
            return {};
        }

        std::vector<T> result;
        std::vector<bool> used(items.size(), false);

        for (size_t count = 0; count < n && count < items.size(); ++count) {
            // Build the list of available items
            std::vector<WeightedItem<T>> available;
            for (size_t i = 0; i < items.size(); ++i) {
                if (!used[i]) {
                    available.emplace_back(items[i].item, items[i].weight);
                }
            }

            if (available.empty()) {
                break;
            }

            const T& selected = weightedChoice(available);

            // Mark as used
            for (size_t i = 0; i < items.size(); ++i) {
                if (!used[i] && items[i].item == selected) {
                    used[i] = true;
                    result.push_back(selected);
                    break;
                }
            }
        }

        return result;
    }

    //==========================================================================
    // Loot tables
    //==========================================================================

    /**
     * @brief Loot table
     *
     * Supports multiple rarity tiers, each with its own probability
     */
    template<typename ItemType>
    class LootTable {
    public:
        /**
         * @brief Add a loot entry
         * @param item The item
         * @param weight Weight (relative probability)
         */
        void add(const ItemType& item, uint64_t weight) {
            items_.emplace_back(item, weight);
        }

        /**
         * @brief Roll one item at random
         * @return Pointer to the rolled item, or nullptr when nothing is rolled
         */
        const ItemType* roll() const {
            if (items_.empty()) {
                return nullptr;
            }

            // Decide whether anything drops (an overall drop rate could be configured here)
            // Simplified here: an item always drops

            return &weightedChoice(items_);
        }

        /**
         * @brief Roll N items (duplicates allowed)
         */
        std::vector<const ItemType*> rollMultiple(size_t n) const {
            std::vector<const ItemType*> result;
            result.reserve(n);

            for (size_t i = 0; i < n; ++i) {
                if (auto* item = roll()) {
                    result.push_back(item);
                }
            }

            return result;
        }

        /**
         * @brief Roll N distinct items
         */
        std::vector<const ItemType*> rollUnique(size_t n) const {
            std::vector<const ItemType*> result;
            if (n > items_.size()) {
                n = items_.size();
            }

            std::vector<bool> used(items_.size(), false);

            for (size_t i = 0; i < n; ++i) {
                // Find the available items
                std::vector<WeightedItem<const ItemType*>> available;
                for (size_t j = 0; j < items_.size(); ++j) {
                    if (!used[j]) {
                        available.emplace_back(&items_[j].item, items_[j].weight);
                    }
                }

                if (available.empty()) {
                    break;
                }

                const ItemType* selected = weightedChoice(available);

                // Mark as used
                for (size_t j = 0; j < items_.size(); ++j) {
                    if (!used[j] && &items_[j].item == selected) {
                        used[j] = true;
                        result.push_back(selected);
                        break;
                    }
                }
            }

            return result;
        }

        size_t size() const { return items_.size(); }
        bool empty() const { return items_.empty(); }

    private:
        std::vector<WeightedItem<ItemType>> items_;
    };

    //==========================================================================
    // Gacha system
    //==========================================================================

    /**
     * @brief Gacha result
     */
    template<typename T>
    struct GachaResult {
        T item;
        bool isNew;         // Whether the item was newly obtained
        bool isRare;        // Whether the item is rare
        uint64_t rarity;    // Rarity tier
    };

    /**
     * @brief Gacha (loot draw) system
     *
     * Supports:
     * - Pity mechanism
     * - Probability boosts
     * - Multiple rarity tiers
     */
    template<typename ItemType>
    class GachaSystem {
    public:
        /**
         * @brief Rarity configuration
         */
        struct RarityConfig {
            uint64_t rarity;         // Rarity tier (higher is rarer)
            double baseProbability;  // Base probability
            uint64_t pityCounter;     // Pity threshold
            double probabilityBoost;  // Probability increase per miss

            RarityConfig(uint64_t r, double p, uint64_t pity = 0, double boost = 0.0)
                : rarity(r), baseProbability(p), pityCounter(pity), probabilityBoost(boost) {}
        };

        /**
         * @brief Player state
         */
        struct PlayerState {
            uint64_t totalPulls = 0;       // Total number of pulls
            std::unordered_map<uint64_t, uint64_t> pityCounters;  // Pity counters per rarity tier
            std::unordered_map<ItemType, uint64_t> ownedItems;    // Owned items
        };

        /**
         * @brief Add a rarity configuration
         */
        void addRarity(const RarityConfig& config) {
            rarities_.push_back(config);
            std::sort(rarities_.begin(), rarities_.end(),
                [](const RarityConfig& a, const RarityConfig& b) {
                    return a.rarity < b.rarity;
                });
        }

        /**
         * @brief Add an item
         */
        void addItem(const ItemType& item, uint64_t rarity) {
            items_[rarity].push_back(item);
        }

        /**
         * @brief Perform one pull
         */
        GachaResult<ItemType> pull(PlayerState& state) {
            state.totalPulls++;

            // Check the pity thresholds
            for (const auto& rarity : rarities_) {
                uint64_t& counter = state.pityCounters[rarity.rarity];
                counter++;

                if (rarity.pityCounter > 0 && counter >= rarity.pityCounter) {
                    counter = 0;
                    return createResult(state, rarity.rarity, true);
                }
            }

            // Regular pull
            return doPull(state);
        }

        /**
         * @brief Perform ten consecutive pulls
         */
        std::vector<GachaResult<ItemType>> pullTen(PlayerState& state) {
            std::vector<GachaResult<ItemType>> results;
            results.reserve(10);

            for (int i = 0; i < 10; ++i) {
                results.push_back(pull(state));
            }

            return results;
        }

    private:
        GachaResult<ItemType> doPull(PlayerState& state) {
            double rand = nextDouble();

            // Pick a rarity tier by probability
            double cumulative = 0.0;
            uint64_t selectedRarity = 0;

            // Compute current probabilities (including boosts)
            for (const auto& rarity : rarities_) {
                uint64_t counter = state.pityCounters[rarity.rarity];
                double boostedProb = rarity.baseProbability +
                    counter * rarity.probabilityBoost;

                cumulative += boostedProb;

                if (rand <= cumulative) {
                    selectedRarity = rarity.rarity;
                    state.pityCounters[rarity.rarity] = 0;  // Reset the counter for this tier
                    break;
                }
            }

            return createResult(state, selectedRarity, false);
        }

        GachaResult<ItemType> createResult(PlayerState& state, uint64_t rarity, bool isPity) {
            auto it = items_.find(rarity);
            if (it == items_.end() || it->second.empty()) {
                // No items for this rarity tier: return a default result
                return {ItemType(), false, isPity, rarity};
            }

            const ItemType& item = Random::choose(it->second);
            bool isNew = state.ownedItems[item]++ == 0;

            return {item, isNew, isPity, rarity};
        }

        static double nextDouble() {
            static thread_local XorShift128Plus rng;
            return rng.nextDouble();
        }

        std::vector<RarityConfig> rarities_;
        std::unordered_map<uint64_t, std::vector<ItemType>> items_;
    };
};

//==============================================================================
// Seeded random number generator (for reproducible randomness)
//==============================================================================

/**
 * @brief Seedable random number generator
 *
 * Use cases:
 * - Map generation (the same seed produces the same map)
 * - Battle replay (reproducible random sequences)
 * - Procedural content generation
 */
class SeededRandom {
public:
    explicit SeededRandom(uint64_t seed = 0)
        : rng_(seed) {}

    /**
     * @brief Reset the seed
     */
    void setSeed(uint64_t seed) {
        rng_.seed(seed);
    }

    /**
     * @brief Save the current state
     */
    uint64_t getState() const {
        // Simplified implementation
        return 0;
    }

    /**
     * @brief Restore the state
     */
    void setState(uint64_t state) {
        // Simplified implementation
    }

    uint64_t operator()() { return rng_(); }
    uint64_t range(uint64_t max) { return rng_.range(max); }
    uint64_t range(uint64_t min, uint64_t max) { return rng_.range(min, max); }
    double nextDouble() { return rng_.nextDouble(); }

private:
    XorShift128Plus rng_;
};

//==============================================================================
// Utility functions
//==============================================================================

/**
 * @brief Generate a random UUID
 */
inline uint64_t generateUuid() {
    static thread_local XorShift128Plus rng(std::chrono::steady_clock::now().time_since_epoch().count());
    return rng();
}

/**
 * @brief Generate a random string
 */
inline std::string randomString(size_t length, const char* charset = "abcdefghijklmnopqrstuvwxyz0123456789") {
    static thread_local XorShift128Plus rng;

    std::string result;
    result.reserve(length);

    size_t charsetLen = std::strlen(charset);
    for (size_t i = 0; i < length; ++i) {
        result.push_back(charset[rng.range(charsetLen - 1)]);
    }

    return result;
}

/**
 * @brief Generate a random color
 */
inline uint32_t randomColor() {
    static thread_local XorShift128Plus rng;
    return rng.range(0x000000, 0xFFFFFF);
}

} // namespace algorithm
} // namespace apollo
