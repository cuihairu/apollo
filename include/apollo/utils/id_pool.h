#pragma once

#include <cstdint>
#include <vector>
#include <memory>
#include <functional>

namespace apollo {
namespace utils {

/**
 * @brief ID pool
 *
 * Efficient ID allocation and recycling.
 * Manages finite resources such as player IDs and room IDs in game servers
 */
class IdPool {
public:
    IdPool() = default;

    /**
     * @brief Constructor
     *
     * @param minId minimum ID (inclusive)
     * @param maxId maximum ID (inclusive)
     */
    IdPool(uint32_t minId, uint32_t maxId);

    /**
     * @brief Constructor
     *
     * @param size ID range size (starting from 0)
     */
    explicit IdPool(uint32_t size);

    ~IdPool() = default;

    // Copying forbidden
    IdPool(const IdPool&) = delete;
    IdPool& operator=(const IdPool&) = delete;

    // Movable
    IdPool(IdPool&&) noexcept = default;
    IdPool& operator=(IdPool&&) noexcept = default;

    /**
     * @brief Allocate an ID
     *
     * @return the allocated ID, or UINT32_MAX if the pool is full
     */
    uint32_t allocate();

    /**
     * @brief Release an ID
     *
     * @param id the ID to release
     */
    void release(uint32_t id);

    /**
     * @brief Whether the ID is available
     *
     * @param id ID value
     * @return true if the ID is in range and unallocated
     */
    bool isValid(uint32_t id) const;

    /**
     * @brief Whether the ID is allocated
     *
     * @param id ID value
     * @return true if the ID is allocated
     */
    bool isAllocated(uint32_t id) const;

    /**
     * @brief Allocated ID count
     */
    uint32_t getAllocatedCount() const { return allocatedCount_; }

    /**
     * @brief Total capacity
     */
    uint32_t capacity() const { return size_; }

    /**
     * @brief Whether the pool is full
     */
    bool isFull() const { return allocatedCount_ == size_; }

    /**
     * @brief Whether the pool is empty
     */
    bool isEmpty() const { return allocatedCount_ == 0; }

    /**
     * @brief Usage ratio (percentage)
     */
    uint32_t getUsage() const {
        if (size_ == 0) return 0;
        return (allocatedCount_ * 100) / size_;
    }

    /**
     * @brief Reset the pool
     */
    void reset();

    /**
     * @brief Pre-allocate an ID (mark as taken)
     *
     * @param id the ID to reserve
     * @return true on success
     */
    bool reserve(uint32_t id);

private:
    uint32_t minId_ = 0;
    uint32_t maxId_ = 0;
    uint32_t size_ = 0;
    uint32_t allocatedCount_ = 0;

    // Bitmap tracks allocation state (more efficient)
    std::vector<uint64_t> bitmap_;

    struct FreeNode {
        uint32_t id;
        FreeNode* next;
    };

    FreeNode* freeList_ = nullptr;
    std::vector<std::unique_ptr<FreeNode>> nodes_;

    void init(uint32_t minId, uint32_t maxId);
    bool getBit(uint32_t id) const;
    void setBit(uint32_t id);
    void clearBit(uint32_t id);
};

/**
 * @brief Generic ID pool
 *
 * Associates an object with each ID
 */
template<typename T>
class ObjectPool {
public:
    explicit ObjectPool(uint32_t capacity)
        : minId_(0), maxId_(capacity - 1), pool_(capacity) {
        for (uint32_t i = 0; i < capacity; ++i) {
            pool_[i].next = (i + 1 < capacity) ? i + 1 : UINT32_MAX;
        }
        freeHead_ = 0;
        freeCount_ = capacity;
    }

    ~ObjectPool() = default;

    // Copying forbidden
    ObjectPool(const ObjectPool&) = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;

    /**
     * @brief Allocate an object slot
     *
     * @param obj the associated object
     * @return the allocated ID, or UINT32_MAX if the pool is full
     */
    uint32_t allocate(T obj) {
        if (freeCount_ == 0) {
            return UINT32_MAX;
        }

        uint32_t id = freeHead_;
        auto& node = pool_[id];
        freeHead_ = node.next;
        node.next = UINT32_MAX;  // mark as in use
        node.object = std::move(obj);
        --freeCount_;

        return id + minId_;
    }

    /**
     * @brief Get an object (without allocating)
     *
     * @param id ID value
     * @return object pointer, or nullptr if the ID is invalid or unallocated
     */
    T* get(uint32_t id) {
        if (id < minId_ || id > maxId_) {
            return nullptr;
        }

        uint32_t index = id - minId_;
        if (pool_[index].next != UINT32_MAX) {
            return nullptr;  // not allocated
        }

        return &pool_[index].object;
    }

    /**
     * @brief Release an object
     *
     * @param id the ID to release
     * @return the released object, or nullptr if the ID is invalid
     */
    std::unique_ptr<T> release(uint32_t id) {
        if (id < minId_ || id > maxId_) {
            return nullptr;
        }

        uint32_t index = id - minId_;
        if (pool_[index].next != UINT32_MAX) {
            return nullptr;  // not allocated
        }

        auto& node = pool_[index];
        auto obj = std::make_unique<T>(std::move(node.object));

        // Push onto the free list
        node.next = freeHead_;
        freeHead_ = index;
        ++freeCount_;

        return obj;
    }

    /**
     * @brief Whether the ID is allocated
     */
    bool isAllocated(uint32_t id) const {
        if (id < minId_ || id > maxId_) {
            return false;
        }
        return pool_[id - minId_].next == UINT32_MAX;
    }

    /**
     * @brief Allocated count
     */
    uint32_t getAllocatedCount() const {
        return (maxId_ - minId_ + 1) - freeCount_;
    }

    /**
     * @brief Capacity
     */
    uint32_t capacity() const {
        return maxId_ - minId_ + 1;
    }

    /**
     * @brief Whether the pool is full
     */
    bool isFull() const {
        return freeCount_ == 0;
    }

    /**
     * @brief Whether the pool is empty
     */
    bool isEmpty() const {
        return freeCount_ == (maxId_ - minId_ + 1);
    }

private:
    struct Node {
        T object;
        uint32_t next;
    };

    uint32_t minId_;
    uint32_t maxId_;
    std::vector<Node> pool_;
    uint32_t freeHead_;
    uint32_t freeCount_;
};

} // namespace utils
} // namespace apollo
