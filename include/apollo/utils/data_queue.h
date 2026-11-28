#pragma once

#include <atomic>
#include <memory>

namespace apollo {
namespace utils {

//==============================================================================
// LockFreeQueue - lock-free queue (MPMC)
//==============================================================================

/**
 * @brief Lock-free queue
 *
 * Lock-free queue based on the Michael & Scott algorithm,
 * supporting multiple producers and multiple consumers.
 */
template<typename T>
class LockFreeQueue {
    struct Node {
        std::atomic<T*> data;
        std::atomic<Node*> next;

        Node() : data(nullptr), next(nullptr) {}
        explicit Node(T* value) : data(value), next(nullptr) {}
    };

public:
    LockFreeQueue() {
        Node* dummy = new Node(nullptr);
        head_.store(dummy);
        tail_.store(dummy);
    }

    ~LockFreeQueue() {
        while (Node* head = head_.load()) {
            head_.store(head->next);
            delete head;
        }
    }

    // No copy / no move
    LockFreeQueue(const LockFreeQueue&) = delete;
    LockFreeQueue& operator=(const LockFreeQueue&) = delete;
    LockFreeQueue(LockFreeQueue&&) = delete;
    LockFreeQueue& operator=(LockFreeQueue&&) = delete;

    /**
     * @brief Enqueue
     *
     * @param value Pointer to the value
     */
    void enqueue(T* value) {
        Node* node = new Node(value);

        while (true) {
            Node* tail = tail_.load();
            Node* next = tail->next.load();

            if (tail == tail_.load()) {
                if (next == nullptr) {
                    if (tail->next.compare_exchange_weak(next, node)) {
                        tail_.compare_exchange_strong(tail, node);
                        return;
                    }
                } else {
                    tail_.compare_exchange_strong(tail, next);
                }
            }
        }
    }

    /**
     * @brief Enqueue (by value)
     */
    void enqueue(const T& value) {
        enqueue(new T(value));
    }

    /**
     * @brief Enqueue (by move)
     */
    void enqueue(T&& value) {
        enqueue(new T(std::move(value)));
    }

    /**
     * @brief Dequeue
     *
     * @return Pointer to the value, or nullptr when the queue is empty
     */
    T* dequeue() {
        while (true) {
            Node* head = head_.load();
            Node* tail = tail_.load();
            Node* next = head->next.load();

            if (head == head_.load()) {
                if (head == tail) {
                    if (next == nullptr) {
                        return nullptr;  // queue is empty
                    }
                    tail_.compare_exchange_strong(tail, next);
                } else {
                    T* value = next->data.load();
                    if (head_.compare_exchange_weak(head, next)) {
                        delete head;
                        return value;
                    }
                }
            }
        }
    }

    /**
     * @brief Check whether the queue is empty
     *
     * Note: under concurrency this value is advisory only.
     */
    bool isEmpty() const {
        Node* head = head_.load();
        Node* tail = tail_.load();
        return (head == tail) && (head->next.load() == nullptr);
    }

private:
    std::atomic<Node*> head_;
    std::atomic<Node*> tail_;
};

//==============================================================================
// SPSCQueue - single-producer single-consumer queue
//==============================================================================

/**
 * @brief Single-producer single-consumer bounded queue
 *
 * A more efficient SPSC implementation without atomic operations.
 */
template<typename T, size_t Size = 1024>
class SPSCQueue {
public:
    SPSCQueue() : readIndex_(0), writeIndex_(0) {
        // Size must be a power of two
        static_assert((Size & (Size - 1)) == 0, "Size must be power of 2");
    }

    ~SPSCQueue() = default;

    // No copy / no move
    SPSCQueue(const SPSCQueue&) = delete;
    SPSCQueue& operator=(const SPSCQueue&) = delete;

    /**
     * @brief Write (producer side)
     */
    bool push(const T& item) {
        size_t currentWrite = writeIndex_;
        size_t nextWrite = (currentWrite + 1) & (Size - 1);

        if (nextWrite == readIndex_) {
            return false;  // queue is full
        }

        data_[currentWrite] = item;
        writeIndex_ = nextWrite;
        return true;
    }

    /**
     * @brief Write (by move)
     */
    bool push(T&& item) {
        size_t currentWrite = writeIndex_;
        size_t nextWrite = (currentWrite + 1) & (Size - 1);

        if (nextWrite == readIndex_) {
            return false;
        }

        data_[currentWrite] = std::move(item);
        writeIndex_ = nextWrite;
        return true;
    }

    /**
     * @brief Read (consumer side)
     */
    bool pop(T& item) {
        size_t currentRead = readIndex_;

        if (currentRead == writeIndex_) {
            return false;  // queue is empty
        }

        item = std::move(data_[currentRead]);
        readIndex_ = (currentRead + 1) & (Size - 1);
        return true;
    }

    /**
     * @brief Check whether the queue is empty
     */
    bool isEmpty() const {
        return readIndex_ == writeIndex_;
    }

    /**
     * @brief Check whether the queue is full
     */
    bool isFull() const {
        size_t nextWrite = (writeIndex_ + 1) & (Size - 1);
        return nextWrite == readIndex_;
    }

    /**
     * @brief Current element count
     */
    size_t size() const {
        return (writeIndex_ - readIndex_) & (Size - 1);
    }

    /**
     * @brief Usable capacity
     */
    static constexpr size_t capacity() {
        return Size - 1;
    }

private:
    alignas(64) T data_[Size];
    alignas(64) size_t readIndex_;   // cache-line aligned
    alignas(64) size_t writeIndex_;  // cache-line aligned
};

//==============================================================================
// MPSCQueue - multi-producer single-consumer queue
//==============================================================================

/**
 * @brief Multi-producer single-consumer queue
 *
 * Linked-list implementation; the consumer side is lock-free.
 */
template<typename T>
class MPSCQueue {
    struct Node {
        T data;
        Node* next;

        template<typename U>
        explicit Node(U&& value) : data(std::forward<U>(value)), next(nullptr) {}
    };

public:
    MPSCQueue() {
        Node* dummy = new Node(T());
        dummy->next = nullptr;
        head_ = dummy;
        tail_.store(dummy);
    }

    ~MPSCQueue() {
        while (Node* head = head_) {
            head_ = head->next;
            delete head;
        }
    }

    // No copy / no move
    MPSCQueue(const MPSCQueue&) = delete;
    MPSCQueue& operator=(const MPSCQueue&) = delete;

    /**
     * @brief Enqueue (thread-safe across multiple producers)
     */
    template<typename U>
    void enqueue(U&& value) {
        Node* node = new Node(std::forward<U>(value));
        Node* prev = tail_.exchange(node, std::memory_order_acq_rel);
        prev->next = node;
    }

    /**
     * @brief Dequeue (single consumer thread only)
     */
    bool dequeue(T& out) {
        Node* head = head_;
        Node* next = head->next;

        if (next == nullptr) {
            return false;  // queue is empty
        }

        out = std::move(next->data);
        head_ = next;
        delete head;
        return true;
    }

    /**
     * @brief Check whether the queue is empty
     */
    bool isEmpty() const {
        return head_->next == nullptr;
    }

private:
    Node* head_;                          // consumer-only access
    std::atomic<Node*> tail_;             // accessed by multiple producers
};

} // namespace utils
} // namespace apollo
