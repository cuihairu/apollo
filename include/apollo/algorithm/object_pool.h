/**
 * @file object_pool.h
 * @brief High-performance object pool implementation
 *
 * Object pools reuse objects to reduce the overhead of frequent allocation/deallocation.
 *
 * Typical use cases:
 * - Timer object reuse
 * - Network packet buffers
 * - Game entities (bullets, effects, etc.)
 * - Short-lived event objects
 *
 * Features:
 * - Thread safety (optional)
 * - Automatic growth
 * - Control over object construction/destruction
 * - Statistics
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>
#include <stack>
#include <queue>
#include <mutex>
#include <atomic>
#include <functional>
#include <type_traits>
#include <initializer_list>

namespace apollo {
namespace utils {

//==============================================================================
// Object pool configuration
//==============================================================================

/**
 * @brief Object pool configuration
 */
struct ObjectPoolConfig {
    size_t initialCapacity = 16;      // Initial capacity
    size_t maxCapacity = 1024;        // Maximum capacity
    size_t growthFactor = 2;          // Growth factor
    bool threadSafe = true;           // Whether the pool is thread-safe
    bool enableStats = false;         // Enable statistics
};

//==============================================================================
// Empty mutex (for the single-threaded version)
//==============================================================================

struct EmptyMutex {
    void lock() const noexcept {}
    void unlock() const noexcept {}
};

//==============================================================================
// Base object pool
//==============================================================================

/**
 * @brief General-purpose object pool
 *
 * @tparam T Object type
 * @tparam ThreadSafe Whether the pool is thread-safe
 */
template <
    typename T,
    bool ThreadSafe = true
>
class ObjectPool {
public:
    using ValueType = T;
    using size_type = std::size_t;
    using Pointer = std::unique_ptr<T, std::function<void(T*)>>;

    //==========================================================================
    // Constructors
    //==========================================================================

    /**
     * @brief Default construction
     */
    ObjectPool()
        : ObjectPool(ObjectPoolConfig{}) {
    }

    /**
     * @brief Construction from a config
     */
    explicit ObjectPool(const ObjectPoolConfig& config)
        : config_(config)
        , allocCount_(0)
        , freeCount_(0)
        , hitCount_(0)
        , missCount_(0) {

        // Pre-allocate objects
        for (size_t i = 0; i < config_.initialCapacity; ++i) {
            free_.push(createObject());
        }
        freeCount_.store(free_.size(), std::memory_order_relaxed);
    }

    /**
     * @brief Destructor
     */
    ~ObjectPool() {
        clear();
    }

    //==========================================================================
    // Copy and move are disabled
    //==========================================================================

    ObjectPool(const ObjectPool&) = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;

    ObjectPool(ObjectPool&&) noexcept = delete;
    ObjectPool& operator=(ObjectPool&&) noexcept = delete;

    //==========================================================================
    // Object acquisition
    //==========================================================================

    /**
     * @brief Acquire an object (automatically returned via a smart pointer)
     *
     * Example usage:
     * @code
     * auto obj = pool.acquire();
     * obj->doSomething();
     * // obj is returned to the pool when it goes out of scope
     * @endcode
     */
    Pointer acquire() {
        T* raw = allocate();

        // Create a custom deleter that automatically returns the object to the pool
        return Pointer(raw, [this](T* ptr) {
            deallocate(ptr);
        });
    }

    /**
     * @brief Acquire a raw pointer (must be returned manually)
     */
    T* allocate() {
        T* obj = nullptr;

        if constexpr (ThreadSafe) {
            std::lock_guard lock(mutex_);
            obj = allocateImpl();
        } else {
            obj = allocateImpl();
        }

        if (obj) {
            hitCount_.fetch_add(1, std::memory_order_relaxed);
        } else {
            missCount_.fetch_add(1, std::memory_order_relaxed);
        }

        return obj;
    }

    //==========================================================================
    // Object return
    //==========================================================================

    /**
     * @brief Return an object to the pool
     */
    void deallocate(T* obj) {
        if (!obj) {
            return;
        }

        // Optional: reset the object state
        if constexpr (std::is_same_v<T, void>) {
            // void cannot be reset
        } else if constexpr (requires { obj->reset(); }) {
            obj->reset();
        }

        if constexpr (ThreadSafe) {
            std::lock_guard lock(mutex_);
            deallocateImpl(obj);
        } else {
            deallocateImpl(obj);
        }
    }

    //==========================================================================
    // Capacity management
    //==========================================================================

    /**
     * @brief Clear the pool
     */
    void clear() {
        if constexpr (ThreadSafe) {
            std::lock_guard lock(mutex_);
            clearImpl();
        } else {
            clearImpl();
        }
    }

    /**
     * @brief Pre-allocate more objects
     */
    void reserve(size_type count) {
        if constexpr (ThreadSafe) {
            std::lock_guard lock(mutex_);
            reserveImpl(count);
        } else {
            reserveImpl(count);
        }
    }

    /**
     * @brief Shrink to the current usage level
     */
    void shrink() {
        if constexpr (ThreadSafe) {
            std::lock_guard lock(mutex_);
            shrinkImpl();
        } else {
            shrinkImpl();
        }
    }

    //==========================================================================
    // State queries
    //==========================================================================

    /**
     * @brief Get the number of currently free objects
     */
    size_type freeCount() const {
        if constexpr (ThreadSafe) {
            return freeCount_.load(std::memory_order_acquire);
        } else {
            return freeCount_.load(std::memory_order_relaxed);
        }
    }

    /**
     * @brief Get the total number of allocated objects
     */
    size_type allocCount() const {
        return allocCount_.load(std::memory_order_relaxed);
    }

    /**
     * @brief Get the hit rate
     */
    double hitRate() const {
        size_type hits = hitCount_.load(std::memory_order_relaxed);
        size_type misses = missCount_.load(std::memory_order_relaxed);
        size_type total = hits + misses;

        return (total > 0) ? static_cast<double>(hits) / total : 0.0;
    }

    /**
     * @brief Statistics
     */
    struct Stats {
        size_type totalAllocated = 0;
        size_type currentlyFree = 0;
        size_type currentlyInUse = 0;
        size_type cacheHits = 0;
        size_type cacheMisses = 0;
        double hitRate = 0.0;
    };

    Stats getStats() const {
        Stats stats;
        stats.totalAllocated = allocCount_.load(std::memory_order_relaxed);
        stats.currentlyFree = freeCount_.load(std::memory_order_acquire);
        stats.currentlyInUse = stats.totalAllocated - stats.currentlyFree;
        stats.cacheHits = hitCount_.load(std::memory_order_relaxed);
        stats.cacheMisses = missCount_.load(std::memory_order_relaxed);
        stats.hitRate = hitRate();
        return stats;
    }

private:
    //==========================================================================
    // Internal implementation (no locking)
    //==========================================================================

    T* allocateImpl() {
        // Try to take an object from the free stack
        if (!free_.empty()) {
            T* obj = free_.top();
            free_.pop();
            freeCount_.store(free_.size(), std::memory_order_relaxed);
            return obj;
        }

        // Check whether the pool can grow
        if (allocCount_.load(std::memory_order_relaxed) < config_.maxCapacity) {
            T* obj = createObject();
            allocCount_.fetch_add(1, std::memory_order_relaxed);
            return obj;
        }

        // Capacity limit reached: return nullptr
        return nullptr;
    }

    void deallocateImpl(T* obj) {
        if (free_.size() < config_.maxCapacity) {
            free_.push(obj);
            freeCount_.store(free_.size(), std::memory_order_relaxed);
        } else {
            // Over the capacity limit: delete outright
            delete obj;
            allocCount_.fetch_sub(1, std::memory_order_relaxed);
        }
    }

    void clearImpl() {
        while (!free_.empty()) {
            delete free_.top();
            free_.pop();
        }
        allocCount_.store(0, std::memory_order_relaxed);
        freeCount_.store(0, std::memory_order_relaxed);
    }

    void reserveImpl(size_type count) {
        size_type currentFree = free_.size();
        if (count <= currentFree) {
            return;
        }

        size_type toAdd = std::min(count - currentFree,
                                   config_.maxCapacity - allocCount_.load(std::memory_order_relaxed));

        for (size_type i = 0; i < toAdd; ++i) {
            free_.push(createObject());
            allocCount_.fetch_add(1, std::memory_order_relaxed);
        }

        freeCount_.store(free_.size(), std::memory_order_relaxed);
    }

    void shrinkImpl() {
        size_type targetSize = allocCount_.load(std::memory_order_relaxed) / 2;

        while (free_.size() > targetSize) {
            delete free_.top();
            free_.pop();
            allocCount_.fetch_sub(1, std::memory_order_relaxed);
        }

        freeCount_.store(free_.size(), std::memory_order_relaxed);
    }

    /**
     * @brief Create a new object
     */
    T* createObject() {
        return new T();
    }

    ObjectPoolConfig config_;
    std::stack<T*> free_;

    mutable std::conditional_t<ThreadSafe, std::mutex, EmptyMutex> mutex_;

    std::atomic<size_type> allocCount_;
    std::atomic<size_type> freeCount_;
    std::atomic<size_type> hitCount_;
    std::atomic<size_type> missCount_;
};

//==============================================================================
// Specialized object pool (with a custom constructor)
//==============================================================================

/**
 * @brief Object pool with a custom factory
 *
 * @tparam T Object type
 * @tparam ThreadSafe Whether the pool is thread-safe
 */
template <
    typename T,
    bool ThreadSafe = true
>
class CustomObjectPool {
public:
    using Factory = std::function<T*()>;
    using Resetter = std::function<void(T*)>;

    /**
     * @brief Constructor
     * @param factory Object factory function
     * @param resetter Object reset function
     * @param config Pool configuration
     */
    CustomObjectPool(
        Factory factory,
        Resetter resetter = nullptr,
        const ObjectPoolConfig& config = ObjectPoolConfig{})
        : factory_(std::move(factory))
        , resetter_(std::move(resetter))
        , config_(config) {

        for (size_t i = 0; i < config_.initialCapacity; ++i) {
            free_.push(factory_());
        }
    }

    /**
     * @brief Destructor
     */
    ~CustomObjectPool() {
        clear();
    }

    /**
     * @brief Acquire an object
     */
    std::unique_ptr<T, std::function<void(T*)>> acquire() {
        T* raw = allocate();

        return std::unique_ptr<T, std::function<void(T*)>>(
            raw,
            [this](T* ptr) { deallocate(ptr); }
        );
    }

    T* allocate() {
        T* obj = nullptr;

        if constexpr (ThreadSafe) {
            std::lock_guard lock(mutex_);
            obj = allocateImpl();
        } else {
            obj = allocateImpl();
        }

        return obj;
    }

    void deallocate(T* obj) {
        if (!obj) {
            return;
        }

        if (resetter_) {
            resetter_(obj);
        }

        if constexpr (ThreadSafe) {
            std::lock_guard lock(mutex_);
            deallocateImpl(obj);
        } else {
            deallocateImpl(obj);
        }
    }

    void clear() {
        if constexpr (ThreadSafe) {
            std::lock_guard lock(mutex_);
            clearImpl();
        } else {
            clearImpl();
        }
    }

private:
    using size_type = size_t;

    T* allocateImpl() {
        if (!free_.empty()) {
            T* obj = free_.top();
            free_.pop();
            return obj;
        }

        if (allocCount_ < config_.maxCapacity) {
            ++allocCount_;
            return factory_();
        }

        return nullptr;
    }

    void deallocateImpl(T* obj) {
        if (free_.size() < config_.maxCapacity) {
            free_.push(obj);
        } else {
            delete obj;
            --allocCount_;
        }
    }

    void clearImpl() {
        while (!free_.empty()) {
            delete free_.top();
            free_.pop();
        }
        allocCount_ = 0;
    }

    Factory factory_;
    Resetter resetter_;
    ObjectPoolConfig config_;
    std::stack<T*> free_;
    mutable std::conditional_t<ThreadSafe, std::mutex, EmptyMutex> mutex_;
    size_type allocCount_ = 0;
};

//==============================================================================
// Fixed-capacity object pool (lock-free, high performance)
//==============================================================================

/**
 * @brief Fixed-capacity ring object pool
 *
 * Suited to fixed-capacity scenarios with very demanding performance requirements.
 * Implemented with a ring buffer; lock-free (only valid for single-producer/single-consumer or single-threaded use).
 *
 * @tparam T Object type
 * @tparam Capacity Fixed capacity (must be a power of 2)
 */
template <
    typename T,
    size_t Capacity
>
class FixedObjectPool {
    static_assert((Capacity & (Capacity - 1)) == 0,
                  "Capacity must be a power of 2");

public:
    static constexpr size_t capacity = Capacity;

    FixedObjectPool() : head_(0), tail_(0) {
        // Pre-construct all objects
        for (size_t i = 0; i < Capacity; ++i) {
            free_[i] = new (&storage_[i]) T();
        }
    }

    ~FixedObjectPool() {
        // Destroy all objects
        for (size_t i = 0; i < Capacity; ++i) {
            if (free_[i]) {
                free_[i]->~T();
            }
        }
    }

    /**
     * @brief Acquire an object
     */
    T* allocate() {
        size_t h = head_.load(std::memory_order_acquire);
        size_t t = tail_.load(std::memory_order_acquire);

        if (h - t >= Capacity) {
            return nullptr;  // Pool is empty
        }

        T* obj = free_[h & (Capacity - 1)];
        head_.store(h + 1, std::memory_order_release);
        return obj;
    }

    /**
     * @brief Return an object
     */
    void deallocate(T* obj) {
        size_t t = tail_.load(std::memory_order_acquire);
        size_t h = head_.load(std::memory_order_acquire);

        if (h - t >= Capacity) {
            return;  // Pool is full: discard
        }

        free_[t & (Capacity - 1)] = obj;
        tail_.store(t + 1, std::memory_order_release);
    }

    /**
     * @brief Get the number of available objects
     */
    size_t available() const {
        size_t h = head_.load(std::memory_order_acquire);
        size_t t = tail_.load(std::memory_order_acquire);
        return h - t;
    }

private:
    using Storage = std::aligned_storage_t<sizeof(T), alignof(T)>;

    Storage storage_[Capacity];
    T* free_[Capacity];
    std::atomic<size_t> head_;  // Allocation position
    std::atomic<size_t> tail_;  // Release position
};

//==============================================================================
// Helper aliases
//==============================================================================

// Thread-safe version
template<typename T>
using ThreadPool = ObjectPool<T, true>;

// Single-threaded version
template<typename T>
using LocalPool = ObjectPool<T, false>;

} // namespace utils
} // namespace apollo
