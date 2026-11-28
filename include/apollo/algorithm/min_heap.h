/**
 * @file min_heap.h
 * @brief Min-heap template implementation
 *
 * A min-heap is a binary heap data structure that supports:
 * - O(1) retrieval of the minimum element
 * - O(log n) element insertion
 * - O(log n) removal of the minimum element
 * - O(log n) element update (decrease-key)
 *
 * Typical use cases:
 * - Timed task scheduling
 * - Priority queues
 * - Dijkstra's shortest-path algorithm
 * - Skill-cast priority management
 */

#pragma once

#include <vector>
#include <functional>
#include <stdexcept>
#include <algorithm>
#include <cstdint>
#include <type_traits>

namespace apollo {
namespace utils {

//==============================================================================
// Min-heap implementation
//==============================================================================

/**
 * @brief Min-heap template
 *
 * @tparam T Element type
 * @tparam Compare Comparator (defaults to std::less, i.e. a min-heap)
 *
 * Features:
 * - Custom comparator support (can be configured as a max-heap)
 * - Element update by index
 * - Removal of arbitrary elements
 * - Exception-safety guarantees
 */
template <
    typename T,
    typename Compare = std::less<T>,
    typename Allocator = std::allocator<T>
>
class MinHeap {
public:
    using value_type = T;
    using size_type = size_t;
    using difference_type = ptrdiff_t;
    using reference = T&;
    using const_reference = const T&;
    using allocator_type = Allocator;

    //==========================================================================
    // Constructors
    //==========================================================================

    MinHeap() = default;

    /**
     * @brief Constructor (with initial capacity)
     */
    explicit MinHeap(size_type capacity, const Allocator& alloc = Allocator())
        : data_(alloc) {
        data_.reserve(capacity);
    }

    /**
     * @brief Constructor (with comparator)
     */
    explicit MinHeap(const Compare& comp, const Allocator& alloc = Allocator())
        : data_(alloc)
        , comp_(comp) {
    }

    /**
     * @brief Range constructor
     */
    template<typename InputIt>
    MinHeap(InputIt first, InputIt last, const Allocator& alloc = Allocator())
        : data_(first, last, alloc) {
        heapify();
    }

    /**
     * @brief Initializer-list constructor
     */
    MinHeap(std::initializer_list<T> init, const Allocator& alloc = Allocator())
        : data_(init, alloc) {
        heapify();
    }

    //==========================================================================
    // Capacity operations
    //==========================================================================

    /**
     * @brief Check whether the heap is empty
     */
    bool empty() const noexcept {
        return data_.empty();
    }

    /**
     * @brief Get the element count
     */
    size_type size() const noexcept {
        return data_.size();
    }

    /**
     * @brief Get the capacity
     */
    size_type capacity() const noexcept {
        return data_.capacity();
    }

    /**
     * @brief Reserve space
     */
    void reserve(size_type newCapacity) {
        data_.reserve(newCapacity);
    }

    /**
     * @brief Shrink the capacity
     */
    void shrink_to_fit() {
        data_.shrink_to_fit();
    }

    //==========================================================================
    // Element access
    //==========================================================================

    /**
     * @brief Get the minimum element (heap top)
     * @throw std::out_of_range If the heap is empty
     */
    const_reference peek() const {
        if (empty()) {
            throw std::out_of_range("MinHeap::peek() - heap is empty");
        }
        return data_.front();
    }

    /**
     * @brief Get the minimum element (heap top), non-throwing variant
     * @return Pointer to the heap top, or nullptr if the heap is empty
     */
    const T* try_peek() const noexcept {
        if (empty()) {
            return nullptr;
        }
        return &data_.front();
    }

    //==========================================================================
    // Modification operations
    //==========================================================================

    /**
     * @brief Insert an element
     * @param value Value to insert
     *
     * Time complexity: O(log n)
     */
    void push(const T& value) {
        data_.push_back(value);
        sift_up(data_.size() - 1);
    }

    /**
     * @brief Insert an element (move semantics)
     */
    void push(T&& value) {
        data_.push_back(std::move(value));
        sift_up(data_.size() - 1);
    }

    /**
     * @brief Construct an element in place
     */
    template<typename... Args>
    void emplace(Args&&... args) {
        data_.emplace_back(std::forward<Args>(args)...);
        sift_up(data_.size() - 1);
    }

    /**
     * @brief Pop the minimum element
     * @throw std::out_of_range If the heap is empty
     *
     * Time complexity: O(log n)
     */
    T pop() {
        if (empty()) {
            throw std::out_of_range("MinHeap::pop() - heap is empty");
        }

        T result = std::move(data_.front());

        if (data_.size() > 1) {
            data_.front() = std::move(data_.back());
        }

        data_.pop_back();

        if (!empty()) {
            sift_down(0);
        }

        return result;
    }

    /**
     * @brief Try to pop the minimum element (non-throwing variant)
     * @return The popped value on success, otherwise a default-constructed T
     */
    T try_pop() noexcept {
        if (empty()) {
            return T{};
        }

        T result = std::move(data_.front());

        if (data_.size() > 1) {
            data_.front() = std::move(data_.back());
        }

        data_.pop_back();

        if (!empty()) {
            sift_down(0);
        }

        return result;
    }

    /**
     * @brief Replace the heap-top element
     *
     * Compared with pop + push, this needs only a single sift_down
     */
    T replace(const T& value) {
        if (empty()) {
            push(value);
            return T{};
        }

        T oldTop = std::move(data_.front());
        data_.front() = value;
        sift_down(0);
        return oldTop;
    }

    T replace(T&& value) {
        if (empty()) {
            push(std::move(value));
            return T{};
        }

        T oldTop = std::move(data_.front());
        data_.front() = std::move(value);
        sift_down(0);
        return oldTop;
    }

    /**
     * @brief Clear the heap
     */
    void clear() noexcept {
        data_.clear();
    }

    //==========================================================================
    // Heap operations
    //==========================================================================

    /**
     * @brief Turn the existing array into a heap
     */
    void heapify() {
        // Start from the last non-leaf node and sift down
        for (size_type i = (data_.size() / 2); i > 0; --i) {
            sift_down(i - 1);
        }
    }

    /**
     * @brief Update the element at the given index
     *
     * If the element's key decreases, sift up
     * If the element's key increases, sift down
     */
    void update(size_type index, const T& newValue) {
        if (index >= data_.size()) {
            throw std::out_of_range("MinHeap::update() - index out of range");
        }

        bool should_go_up = comp_(newValue, data_[index]);
        data_[index] = newValue;

        if (should_go_up) {
            sift_up(index);
        } else {
            sift_down(index);
        }
    }

    /**
     * @brief Remove the element at the given index
     */
    void erase(size_type index) {
        if (index >= data_.size()) {
            throw std::out_of_range("MinHeap::erase() - index out of range");
        }

        // Move the last element into the position being removed
        if (index != data_.size() - 1) {
            data_[index] = std::move(data_.back());
            data_.pop_back();

            // Decide whether to sift up or sift down
            size_type parent = (index - 1) / 2;
            if (index > 0 && comp_(data_[index], data_[parent])) {
                sift_up(index);
            } else {
                sift_down(index);
            }
        } else {
            data_.pop_back();
        }
    }

    //==========================================================================
    // Iterator support
    //==========================================================================

    /**
     * @brief Get an iterator over the underlying data
     * Note: modifying the container invalidates iterators
     */
    const T* data() const noexcept {
        return data_.data();
    }

    //==========================================================================
    // Comparator access
    //==========================================================================

    const Compare& get_compare() const noexcept {
        return comp_;
    }

    void set_compare(const Compare& comp) noexcept {
        comp_ = comp;
        heapify();  // The heap must be rebuilt after the comparator changes
    }

private:
    //==========================================================================
    // Internal helpers
    //==========================================================================

    /**
     * @brief Sift up (sift-up / swim)
     */
    void sift_up(size_type index) {
        while (index > 0) {
            size_type parent = (index - 1) / 2;

            if (!comp_(data_[index], data_[parent])) {
                break;
            }

            // Swap the parent and child nodes
            using std::swap;
            swap(data_[index], data_[parent]);
            index = parent;
        }
    }

    /**
     * @brief Sift down (sift-down / sink)
     */
    void sift_down(size_type index) {
        const size_type size = data_.size();

        while (true) {
            size_type left = 2 * index + 1;
            size_type right = 2 * index + 2;
            size_type smallest = index;

            // Find the smallest among the parent node and its two children
            if (left < size && comp_(data_[left], data_[smallest])) {
                smallest = left;
            }

            if (right < size && comp_(data_[right], data_[smallest])) {
                smallest = right;
            }

            if (smallest == index) {
                break;  // Heap property satisfied
            }

            // Swap
            using std::swap;
            swap(data_[index], data_[smallest]);
            index = smallest;
        }
    }

    std::vector<T, Allocator> data_;
    Compare comp_;
};

//==============================================================================
// Convenience aliases
//==============================================================================

/**
 * @brief Max-heap (using std::greater)
 */
template<typename T, typename Allocator = std::allocator<T>>
using MaxHeap = MinHeap<T, std::greater<T>, Allocator>;

//==============================================================================
// Index-based min-heap (supports efficient removal)
//==============================================================================

/**
 * @brief Indexable min-heap
 *
 * Differences from a plain min-heap:
 * - Each element keeps an index for fast lookup and removal
 * - Elements can be removed directly by external ID
 *
 * Typical use cases:
 * - Timer management (removal via timer_id)
 * - Task scheduling (cancellation via task_id)
 */
template <
    typename T,
    typename IdType = uint64_t,
    typename Compare = std::less<T>
>
class IndexedHeap {
public:
    using value_type = T;
    using id_type = IdType;
    using size_type = size_t;

    /**
     * @brief Heap node (holds the value and the external ID)
     */
    struct Node {
        T value;
        IdType id;
        size_type heapIndex;  // Position within the heap array

        Node() = default;
        Node(const T& v, IdType i) : value(v), id(i), heapIndex(0) {}
        Node(T&& v, IdType i) : value(std::move(v)), id(i), heapIndex(0) {}
    };

    IndexedHeap() = default;

    /**
     * @brief Check whether the heap is empty
     */
    bool empty() const noexcept {
        return heap_.empty();
    }

    /**
     * @brief Get the element count
     */
    size_type size() const noexcept {
        return heap_.size();
    }

    /**
     * @brief Insert an element
     * @param id External ID (used for later removal)
     * @param value Value
     */
    void push(IdType id, const T& value) {
        if (idToIndex_.find(id) != idToIndex_.end()) {
            return;  // ID already exists
        }

        size_type index = heap_.size();
        heap_.emplace_back(value, id);
        heap_.back().heapIndex = index;
        idToIndex_[id] = index;

        sift_up(index);
    }

    void push(IdType id, T&& value) {
        if (idToIndex_.find(id) != idToIndex_.end()) {
            return;
        }

        size_type index = heap_.size();
        heap_.emplace_back(std::move(value), id);
        heap_.back().heapIndex = index;
        idToIndex_[id] = index;

        sift_up(index);
    }

    /**
     * @brief Pop the minimum element
     */
    std::pair<IdType, T> pop() {
        if (empty()) {
            throw std::out_of_range("IndexedHeap::pop() - heap is empty");
        }

        Node top = heap_.front();
        idToIndex_.erase(top.id);

        if (heap_.size() > 1) {
            heap_.front() = std::move(heap_.back());
            heap_.front().heapIndex = 0;
            heap_.pop_back();
            sift_down(0);
        } else {
            heap_.pop_back();
        }

        return {top.id, std::move(top.value)};
    }

    /**
     * @brief Remove an element by ID
     * @return Whether the removal succeeded
     */
    bool erase(IdType id) {
        auto it = idToIndex_.find(id);
        if (it == idToIndex_.end()) {
            return false;
        }

        size_type index = it->second;
        erase_at_index(index);
        return true;
    }

    /**
     * @brief Update an element value by ID
     */
    bool update(IdType id, const T& newValue) {
        auto it = idToIndex_.find(id);
        if (it == idToIndex_.end()) {
            return false;
        }

        size_type index = it->second;
        bool should_go_up = comp_(newValue, heap_[index].value);
        heap_[index].value = newValue;

        if (should_go_up) {
            sift_up(index);
        } else {
            sift_down(index);
        }

        return true;
    }

    /**
     * @brief Check whether an ID exists
     */
    bool contains(IdType id) const {
        return idToIndex_.find(id) != idToIndex_.end();
    }

    /**
     * @brief Get the heap-top element
     */
    const T& peek() const {
        if (empty()) {
            throw std::out_of_range("IndexedHeap::peek() - heap is empty");
        }
        return heap_.front().value;
    }

    /**
     * @brief Clear
     */
    void clear() {
        heap_.clear();
        idToIndex_.clear();
    }

private:
    void sift_up(size_type index) {
        while (index > 0) {
            size_type parent = (index - 1) / 2;

            if (!comp_(heap_[index].value, heap_[parent].value)) {
                break;
            }

            swap_nodes(index, parent);
            index = parent;
        }
    }

    void sift_down(size_type index) {
        const size_type size = heap_.size();

        while (true) {
            size_type left = 2 * index + 1;
            size_type right = 2 * index + 2;
            size_type smallest = index;

            if (left < size && comp_(heap_[left].value, heap_[smallest].value)) {
                smallest = left;
            }

            if (right < size && comp_(heap_[right].value, heap_[smallest].value)) {
                smallest = right;
            }

            if (smallest == index) {
                break;
            }

            swap_nodes(index, smallest);
            index = smallest;
        }
    }

    void erase_at_index(size_type index) {
        if (index >= heap_.size()) {
            return;
        }

        IdType id = heap_[index].id;
        idToIndex_.erase(id);

        if (index == heap_.size() - 1) {
            heap_.pop_back();
            return;
        }

        heap_[index] = std::move(heap_.back());
        heap_[index].heapIndex = index;
        idToIndex_[heap_[index].id] = index;
        heap_.pop_back();

        // Decide whether to sift up or sift down
        size_type parent = (index > 0) ? (index - 1) / 2 : 0;
        if (index > 0 && comp_(heap_[index].value, heap_[parent].value)) {
            sift_up(index);
        } else {
            sift_down(index);
        }
    }

    void swap_nodes(size_type i, size_type j) {
        using std::swap;
        swap(heap_[i], heap_[j]);
        heap_[i].heapIndex = i;
        heap_[j].heapIndex = j;
        idToIndex_[heap_[i].id] = i;
        idToIndex_[heap_[j].id] = j;
    }

    std::vector<Node> heap_;
    std::unordered_map<IdType, size_type> idToIndex_;
    Compare comp_;
};

} // namespace utils
} // namespace apollo
