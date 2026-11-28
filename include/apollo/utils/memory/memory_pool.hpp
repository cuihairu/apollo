#pragma once

#include <vector>
#include <memory>
#include <mutex>
#include <cstddef>
#include <atomic>
#include <functional>
#include <stack>
#include <array>

namespace apollo {

/// Object pool - reuses objects to reduce memory allocations
template<typename T>
class ObjectPool {
public:
    /// Constructor
    /// @param initialSize initial object count
    /// @param maxSize maximum object count
    explicit ObjectPool(size_t initialSize = 16, size_t maxSize = 256)
        : maxSize_(maxSize) {
        for (size_t i = 0; i < initialSize; ++i) {
            pool_.push_back(std::make_unique<T>());
        }
    }

    /// Acquire an object
    std::unique_ptr<T, std::function<void(T*)>> Acquire() {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!pool_.empty()) {
            auto obj = std::move(pool_.back());
            pool_.pop_back();

            // Custom deleter: returns the object to the pool
            return std::unique_ptr<T, std::function<void(T*)>>(
                obj.release(),
                [this](T* ptr) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (pool_.size() < maxSize_) {
                        pool_.push_back(std::unique_ptr<T>(ptr));
                    } else {
                        delete ptr;
                    }
                }
            );
        }

        // Pool empty; create a new object
        return std::unique_ptr<T, std::function<void(T*)>>(
            new T(),
            [this](T* ptr) {
                std::lock_guard<std::mutex> lock(mutex_);
                if (pool_.size() < maxSize_) {
                    pool_.push_back(std::unique_ptr<T>(ptr));
                } else {
                    delete ptr;
                }
            }
        );
    }

    /// Available object count in the pool
    size_t GetAvailableCount() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return pool_.size();
    }

    /// Clear the pool
    void Clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        pool_.clear();
    }

private:
    std::vector<std::unique_ptr<T>> pool_;
    mutable std::mutex mutex_;
    size_t maxSize_;
};

/// Block pool - fixed-size memory block manager
class MemoryPool {
public:
    /// Constructor
    /// @param blockSize block size in bytes
    /// @param initialBlocks initial block count
    /// @param maxBlocks maximum block count
    explicit MemoryPool(size_t blockSize, size_t initialBlocks = 16, size_t maxBlocks = 256)
        : blockSize_(blockSize), maxBlocks_(maxBlocks) {

        // Allocate a large chunk
        size_t chunkSize = blockSize_ * initialBlocks;
        chunk_ = std::make_unique<char[]>(chunkSize);

        // Initialize the free list
        for (size_t i = 0; i < initialBlocks; ++i) {
            auto* block = chunk_.get() + i * blockSize_;
            freeBlocks_.push(block);
        }
    }

    /// Allocate a memory block
    void* Allocate() {
        std::lock_guard<std::mutex> lock(mutex_);

        if (freeBlocks_.empty()) {
            if (allocatedBlocks_ >= maxBlocks_) {
                return nullptr;  // reached the maximum
            }

            // Allocate a new memory block
            auto* block = new char[blockSize_];
            allocatedBlocks_++;
            return block;
        }

        auto* block = freeBlocks_.top();
        freeBlocks_.pop();
        return block;
    }

    /// Deallocate a memory block
    void Deallocate(void* ptr) {
        if (!ptr) {
            return;
        }

        std::lock_guard<std::mutex> lock(mutex_);

        // Check whether this is a pool-allocated block
        char* p = static_cast<char*>(ptr);
        if (p >= chunk_.get() && p < chunk_.get() + blockSize_ * initialBlocks_) {
            freeBlocks_.push(p);
        } else {
            delete[] static_cast<char*>(ptr);
            allocatedBlocks_--;
        }
    }

    /// Block size
    size_t GetBlockSize() const { return blockSize_; }

    /// Free block count
    size_t GetFreeBlockCount() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return freeBlocks_.size();
    }

private:
    size_t blockSize_;
    size_t initialBlocks_;
    size_t maxBlocks_;
    std::unique_ptr<char[]> chunk_;
    std::stack<void*> freeBlocks_;
    std::atomic<size_t> allocatedBlocks_{0};
    mutable std::mutex mutex_;
};

/// Memory pool manager - manages pools of various block sizes
class MemoryPoolManager {
public:
    /// Singleton instance
    static MemoryPoolManager& Instance() {
        static MemoryPoolManager instance;
        return instance;
    }

    /// Allocate memory
    void* Allocate(size_t size) {
        // Round up to a suitable block size
        size_t adjustedSize = AdjustSize(size);
        size_t index = GetPoolIndex(adjustedSize);

        std::lock_guard<std::mutex> lock(mutex_);

        auto& pool = pools_[index];
        if (!pool) {
            // Create a new memory pool
            size_t initialBlocks = 16;
            size_t maxBlocks = 256;
            pool = std::make_unique<MemoryPool>(adjustedSize, initialBlocks, maxBlocks);
        }

        return pool->Allocate();
    }

    /// Deallocate memory
    void Deallocate(void* ptr, size_t size) {
        if (!ptr) {
            return;
        }

        size_t adjustedSize = AdjustSize(size);
        size_t index = GetPoolIndex(adjustedSize);

        std::lock_guard<std::mutex> lock(mutex_);

        auto& pool = pools_[index];
        if (pool) {
            pool->Deallocate(ptr);
        }
    }

    /// Pool statistics
    struct PoolStats {
        size_t totalAllocated;
        size_t totalDeallocated;
        size_t currentUsage;
        size_t poolCount;
    };

    PoolStats GetStats() const {
        std::lock_guard<std::mutex> lock(mutex_);
        PoolStats stats{};
        stats.poolCount = pools_.size();
        return stats;
    }

private:
    MemoryPoolManager() = default;
    ~MemoryPoolManager() = default;

    // Round size up to the nearest power of two
    size_t AdjustSize(size_t size) {
        if (size <= 8) return 8;
        if (size <= 16) return 16;
        if (size <= 32) return 32;
        if (size <= 64) return 64;
        if (size <= 128) return 128;
        if (size <= 256) return 256;
        if (size <= 512) return 512;
        if (size <= 1024) return 1024;
        if (size <= 2048) return 2048;
        if (size <= 4096) return 4096;
        return ((size + 4095) / 4096) * 4096;
    }

    // Get the pool index for a given size
    size_t GetPoolIndex(size_t size) {
        switch (size) {
            case 8:   return 0;
            case 16:  return 1;
            case 32:  return 2;
            case 64:  return 3;
            case 128: return 4;
            case 256: return 5;
            case 512: return 6;
            case 1024:return 7;
            case 2048:return 8;
            case 4096:return 9;
            default: return 10;
        }
    }

    mutable std::mutex mutex_;
    std::array<std::unique_ptr<MemoryPool>, 11> pools_;
};

}  // namespace apollo

/// Custom allocator - backed by the memory pool
template<typename T>
struct PoolAllocator {
    using value_type = T;

    PoolAllocator() noexcept {}

    template<typename U>
    PoolAllocator(const PoolAllocator<U>&) noexcept {}

    T* allocate(size_t n) {
        if (n == 1) {
            return static_cast<T*>(
                apollo::MemoryPoolManager::Instance().Allocate(sizeof(T))
            );
        }
        return new T[n];
    }

    void deallocate(T* ptr, size_t n) noexcept {
        if (n == 1) {
            apollo::MemoryPoolManager::Instance().Deallocate(ptr, sizeof(T));
        } else {
            delete[] ptr;
        }
    }

    template<typename U>
    bool operator==(const PoolAllocator<U>&) const noexcept {
        return true;
    }

    template<typename U>
    bool operator!=(const PoolAllocator<U>&) const noexcept {
        return false;
    }
};