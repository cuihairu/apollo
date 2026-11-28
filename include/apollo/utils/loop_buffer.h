#pragma once

#include <vector>
#include <memory>
#include <cstring>
#include <stdexcept>
#include <type_traits>

namespace apollo {
namespace utils {

/**
 * @brief Ring buffer
 *
 * Fixed-size circular queue supporting contiguous read/write
 */
template<typename T>
class LoopBuffer {
public:
    /**
     * @brief Constructor
     *
     * @param capacity capacity
     */
    explicit LoopBuffer(size_t capacity)
        : capacity_(capacity), data_(capacity) {
    }

    /**
     * @brief Constructor
     *
     * @param capacity capacity
     * @param initialValue initial value
     */
    LoopBuffer(size_t capacity, const T& initialValue)
        : capacity_(capacity), data_(capacity, initialValue) {
    }

    ~LoopBuffer() = default;

    // Copying forbidden
    LoopBuffer(const LoopBuffer&) = delete;
    LoopBuffer& operator=(const LoopBuffer&) = delete;

    // Movable
    LoopBuffer(LoopBuffer&&) = default;
    LoopBuffer& operator=(LoopBuffer&&) = default;

    /**
     * @brief Write data
     *
     * @param data data pointer
     * @param size element count
     * @return number of elements actually written
     */
    size_t write(const T* data, size_t size) {
        if (data == nullptr || size == 0) {
            return 0;
        }

        size_t available = availableWrite();
        size_t toWrite = (size < available) ? size : available;

        if (toWrite == 0) {
            return 0;
        }

        size_t writePos = writePos_ % capacity_;
        size_t contiguous = capacity_ - writePos;
        size_t firstChunk = (toWrite < contiguous) ? toWrite : contiguous;

        // First segment
        std::copy(data, data + firstChunk, data_.begin() + writePos);

        // Second segment (wraps around)
        if (toWrite > firstChunk) {
            std::copy(data + firstChunk, data + toWrite, data_.begin());
        }

        writePos_ += toWrite;
        return toWrite;
    }

    /**
     * @brief Write a single element
     */
    bool push(const T& item) {
        if (availableWrite() == 0) {
            return false;
        }
        data_[writePos_ % capacity_] = item;
        ++writePos_;
        return true;
    }

    /**
     * @brief Write a single element by move
     */
    bool push(T&& item) {
        if (availableWrite() == 0) {
            return false;
        }
        data_[writePos_ % capacity_] = std::move(item);
        ++writePos_;
        return true;
    }

    /**
     * @brief Read data
     *
     * @param buffer output buffer
     * @param size element count to read
     * @return number of elements actually read
     */
    size_t read(T* buffer, size_t size) {
        if (buffer == nullptr || size == 0) {
            return 0;
        }

        size_t available = availableRead();
        size_t toRead = (size < available) ? size : available;

        if (toRead == 0) {
            return 0;
        }

        size_t readPos = readPos_ % capacity_;
        size_t contiguous = capacity_ - readPos;
        size_t firstChunk = (toRead < contiguous) ? toRead : contiguous;

        // First segment
        std::copy(data_.begin() + readPos, data_.begin() + readPos + firstChunk, buffer);

        // Second segment (wraps around)
        if (toRead > firstChunk) {
            std::copy(data_.begin(), data_.begin() + (toRead - firstChunk), buffer + firstChunk);
        }

        readPos_ += toRead;
        return toRead;
    }

    /**
     * @brief Read a single element
     */
    bool pop(T& item) {
        if (availableRead() == 0) {
            return false;
        }
        item = std::move(data_[readPos_ % capacity_]);
        ++readPos_;
        return true;
    }

    /**
     * @brief Peek the first element (without removing it)
     */
    T* front() {
        if (availableRead() == 0) {
            return nullptr;
        }
        return &data_[readPos_ % capacity_];
    }

    /**
     * @brief Peek the first element (without removing it)
     */
    const T* front() const {
        if (availableRead() == 0) {
            return nullptr;
        }
        return &data_[readPos_ % capacity_];
    }

    /**
     * @brief Readable element count
     */
    size_t availableRead() const {
        return writePos_ - readPos_;
    }

    /**
     * @brief Writable element count
     */
    size_t availableWrite() const {
        return capacity_ - (writePos_ - readPos_);
    }

    /**
     * @brief Whether the buffer is empty
     */
    bool isEmpty() const {
        return writePos_ == readPos_;
    }

    /**
     * @brief Whether the buffer is full
     */
    bool isFull() const {
        return (writePos_ - readPos_) == capacity_;
    }

    /**
     * @brief Capacity
     */
    size_t capacity() const {
        return capacity_;
    }

    /**
     * @brief Clear the buffer
     */
    void clear() {
        readPos_ = 0;
        writePos_ = 0;
    }

    /**
     * @brief Access the contiguous readable region directly
     *
     * @param start pointer to the region start
     * @param size readable size
     */
    void getReadRegion(const T** start, size_t& size) const {
        size_t avail = availableRead();
        if (avail == 0) {
            *start = nullptr;
            size = 0;
            return;
        }

        size_t readPos = readPos_ % capacity_;
        size_t contiguous = capacity_ - readPos;
        size = (avail < contiguous) ? avail : contiguous;
        *start = &data_[readPos];
    }

    /**
     * @brief Skip the given number of elements
     */
    void skip(size_t size) {
        size_t avail = availableRead();
        size_t toSkip = (size < avail) ? size : avail;
        readPos_ += toSkip;
    }

    /**
     * @brief Commit written data (for direct writes)
     */
    void commitWrite(size_t size) {
        size_t avail = availableWrite();
        size_t toCommit = (size < avail) ? size : avail;
        writePos_ += toCommit;
    }

    /**
     * @brief Writable region
     */
    void getWriteRegion(T** start, size_t& size) {
        size_t avail = availableWrite();
        if (avail == 0) {
            *start = nullptr;
            size = 0;
            return;
        }

        size_t writePos = writePos_ % capacity_;
        size_t contiguous = capacity_ - writePos;
        size = (avail < contiguous) ? avail : contiguous;
        *start = &data_[writePos];
    }

private:
    size_t capacity_;
    std::vector<T> data_;
    size_t readPos_ = 0;
    size_t writePos_ = 0;
};

//==============================================================================
// ByteLoopBuffer - byte ring-buffer specialization
//==============================================================================

/**
 * @brief Byte ring buffer
 *
 * Byte-optimized variant
 */
class ByteLoopBuffer {
public:
    explicit ByteLoopBuffer(size_t capacity)
        : capacity_(capacity), data_(capacity) {
    }

    size_t write(const void* data, size_t size);
    size_t read(void* buffer, size_t size);
    size_t peek(void* buffer, size_t size) const;
    void skip(size_t size);
    void clear();

    size_t availableRead() const { return writePos_ - readPos_; }
    size_t availableWrite() const { return capacity_ - (writePos_ - readPos_); }
    bool isEmpty() const { return writePos_ == readPos_; }
    bool isFull() const { return (writePos_ - readPos_) == capacity_; }
    size_t capacity() const { return capacity_; }

private:
    size_t capacity_;
    std::vector<uint8_t> data_;
    size_t readPos_ = 0;
    size_t writePos_ = 0;
};

inline size_t ByteLoopBuffer::write(const void* data, size_t size) {
    if (data == nullptr || size == 0) {
        return 0;
    }

    const uint8_t* src = static_cast<const uint8_t*>(data);
    size_t available = availableWrite();
    size_t toWrite = (size < available) ? size : available;

    if (toWrite == 0) {
        return 0;
    }

    size_t writePos = writePos_ % capacity_;
    size_t contiguous = capacity_ - writePos;
    size_t firstChunk = (toWrite < contiguous) ? toWrite : contiguous;

    std::memcpy(data_.data() + writePos, src, firstChunk);

    if (toWrite > firstChunk) {
        std::memcpy(data_.data(), src + firstChunk, toWrite - firstChunk);
    }

    writePos_ += toWrite;
    return toWrite;
}

inline size_t ByteLoopBuffer::read(void* buffer, size_t size) {
    size_t read = peek(buffer, size);
    skip(read);
    return read;
}

inline size_t ByteLoopBuffer::peek(void* buffer, size_t size) const {
    if (buffer == nullptr || size == 0) {
        return 0;
    }

    uint8_t* dst = static_cast<uint8_t*>(buffer);
    size_t available = availableRead();
    size_t toRead = (size < available) ? size : available;

    if (toRead == 0) {
        return 0;
    }

    size_t readPos = readPos_ % capacity_;
    size_t contiguous = capacity_ - readPos;
    size_t firstChunk = (toRead < contiguous) ? toRead : contiguous;

    std::memcpy(dst, data_.data() + readPos, firstChunk);

    if (toRead > firstChunk) {
        std::memcpy(dst + firstChunk, data_.data(), toRead - firstChunk);
    }

    return toRead;
}

inline void ByteLoopBuffer::skip(size_t size) {
    size_t avail = availableRead();
    size_t toSkip = (size < avail) ? size : avail;
    readPos_ += toSkip;
}

inline void ByteLoopBuffer::clear() {
    readPos_ = 0;
    writePos_ = 0;
}

} // namespace utils
} // namespace apollo
