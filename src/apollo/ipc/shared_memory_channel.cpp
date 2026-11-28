/**
 * @file shared_memory_channel.cpp
 * @brief Shared memory + FlatBuffers zero-copy IPC implementation
 */

#include "apollo/ipc/shared_memory_channel.h"
#include <cstring>
#include <iostream>

namespace apollo {
namespace ipc {

//==============================================================================
// Constants
//==============================================================================

namespace {
    constexpr uint32_t SHM_MAGIC = 0x41504C53;  // "APLS" - Apollo Shared Memory
    constexpr size_t ALIGNMENT = 64;            // Cache-line alignment
}

//==============================================================================
// SharedMemoryRingBuffer implementation
//==============================================================================

SharedMemoryRingBuffer::SharedMemoryRingBuffer(const std::string& name, size_t capacity)
    : name_(name)
    , capacity_(capacity)
    , totalSize_(sizeof(Header) + capacity) {
    // Align to the cache line
    totalSize_ = (totalSize_ + ALIGNMENT - 1) & ~(ALIGNMENT - 1);
}

SharedMemoryRingBuffer::~SharedMemoryRingBuffer() {
    close();
}

bool SharedMemoryRingBuffer::create() {
#ifdef _WIN32
    // Windows: CreateFileMapping
    handle_ = CreateFileMappingA(
        INVALID_HANDLE_VALUE,
        nullptr,
        PAGE_READWRITE,
        0,
        static_cast<DWORD>(totalSize_),
        name_.c_str()
    );

    if (!handle_) {
        std::cerr << "Failed to create file mapping: " << GetLastError() << "\n";
        return false;
    }

    void* ptr = MapViewOfFile(
        handle_,
        FILE_MAP_ALL_ACCESS,
        0, 0,
        totalSize_
    );

    if (!ptr) {
        std::cerr << "Failed to map view: " << GetLastError() << "\n";
        CloseHandle(handle_);
        handle_ = nullptr;
        return false;
    }

    // Initialize the Header
    header_ = static_cast<Header*>(ptr);
    new (header_) Header{
        .writePos = 0,
        .readPos = 0,
        .count = 0,
        .capacity = capacity_,
        .magic = SHM_MAGIC
    };

    data_ = reinterpret_cast<uint8_t*>(header_ + 1);
    owner_ = true;

#else
    // Linux/Unix: shm_open + mmap
    fd_ = shm_open(name_.c_str(), O_CREAT | O_RDWR, 0666);
    if (fd_ < 0) {
        std::cerr << "Failed to open shared memory: " << strerror(errno) << "\n";
        return false;
    }

    // Set the size
    if (ftruncate(fd_, totalSize_) < 0) {
        std::cerr << "Failed to set size: " << strerror(errno) << "\n";
        ::close(fd_);
        fd_ = -1;
        return false;
    }

    // Map the memory
    void* ptr = mmap(nullptr, totalSize_, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
    if (ptr == MAP_FAILED) {
        std::cerr << "Failed to mmap: " << strerror(errno) << "\n";
        ::close(fd_);
        fd_ = -1;
        return false;
    }

    // Initialize the Header
    header_ = static_cast<Header*>(ptr);
    new (header_) Header{
        .writePos = 0,
        .readPos = 0,
        .count = 0,
        .capacity = capacity_,
        .magic = SHM_MAGIC
    };

    data_ = reinterpret_cast<uint8_t*>(header_ + 1);
    owner_ = true;
#endif

    return true;
}

bool SharedMemoryRingBuffer::open() {
#ifdef _WIN32
    handle_ = OpenFileMappingA(
        FILE_MAP_ALL_ACCESS,
        FALSE,
        name_.c_str()
    );

    if (!handle_) {
        return false;
    }

    void* ptr = MapViewOfFile(handle_, FILE_MAP_ALL_ACCESS, 0, 0, totalSize_);
    if (!ptr) {
        CloseHandle(handle_);
        handle_ = nullptr;
        return false;
    }

    header_ = static_cast<Header*>(ptr);
    if (header_->magic != SHM_MAGIC) {
        std::cerr << "Invalid shared memory magic\n";
        UnmapViewOfFile(ptr);
        CloseHandle(handle_);
        handle_ = nullptr;
        return false;
    }
    // Without a capacity check, reader and writer index by their own sizes -> OOB (audit P0#4(ii))
    if (header_->capacity != capacity_) {
        std::cerr << "Shared memory capacity mismatch: " << header_->capacity
                  << " != " << capacity_ << "\n";
        UnmapViewOfFile(ptr);
        CloseHandle(handle_);
        handle_ = nullptr;
        return false;
    }

    data_ = reinterpret_cast<uint8_t*>(header_ + 1);
    owner_ = false;

#else
    fd_ = shm_open(name_.c_str(), O_RDWR, 0666);
    if (fd_ < 0) {
        return false;
    }

    void* ptr = mmap(nullptr, totalSize_, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
    if (ptr == MAP_FAILED) {
        ::close(fd_);
        fd_ = -1;
        return false;
    }

    header_ = static_cast<Header*>(ptr);
    if (header_->magic != SHM_MAGIC) {
        std::cerr << "Invalid shared memory magic\n";
        munmap(ptr, totalSize_);
        ::close(fd_);
        fd_ = -1;
        return false;
    }
    // Without a capacity check, reader and writer index by their own sizes -> OOB (audit P0#4(ii))
    if (header_->capacity != capacity_) {
        std::cerr << "Shared memory capacity mismatch: " << header_->capacity
                  << " != " << capacity_ << "\n";
        munmap(ptr, totalSize_);
        ::close(fd_);
        fd_ = -1;
        return false;
    }

    data_ = reinterpret_cast<uint8_t*>(header_ + 1);
    owner_ = false;
#endif

    return true;
}

void SharedMemoryRingBuffer::close() {
    if (data_) {
#ifdef _WIN32
        UnmapViewOfFile(header_);
#else
        munmap(header_, totalSize_);
#endif
        data_ = nullptr;
        header_ = nullptr;
    }

#ifdef _WIN32
    if (handle_) {
        CloseHandle(handle_);
        handle_ = nullptr;
    }
#else
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }

    // If we are the creator, unlink the shared memory
    if (owner_) {
        shm_unlink(name_.c_str());
    }
#endif
}

void* SharedMemoryRingBuffer::allocate(size_t size, uint32_t type) {
    size_t totalSize = sizeof(MessageBlock) + size;
    size_t writePos = header_->writePos.load(std::memory_order_relaxed);
    size_t readPos = header_->readPos.load(std::memory_order_acquire);

    // Check available space. writePos == readPos is ambiguous: count==0 means an empty ring;
    // count>0 means a wrap-around standoff (after an exact-fill commit to 0 the writer climbs to meet
    // the reader), unread [readPos,capacity) U [0,writePos) covers the whole ring with zero free space --
    // the old `capacity - writePos + readPos` mistakes a full ring for free space and overwrites zero-copy
    // messages inside the reader read()-consume() window (stress tests reproduced torn messages).
    size_t available;
    if (writePos > readPos) {
        available = capacity_ - writePos + readPos;  // Unread [readPos, writePos)
    } else if (writePos < readPos) {
        available = readPos - writePos;              // Unread tail [readPos, capacity)
    } else {
        available = (header_->count.load(std::memory_order_acquire) == 0)
            ? capacity_ : 0;
    }

    if (available < totalSize) {
        return nullptr;  // Not enough space
    }

    // Handle wrap-around
    if (writePos + totalSize > capacity_) {
        // Wrap prerequisite: reader fully drained (count==0, readPos at the tail edge).
        // count==0 is a lower bound, so the snapshot is exact. If the previous lap still has unread data while
        // wrapping and climbing [0,readPos), one writePos cannot represent both the climbing frontier and
        // the old tail frontier: when writer reaches writePos==readPos, available falsely reports the full ring
        // free and overwrites previous-lap unread data / zero-copy messages in the reader read()-consume() window
        // (stress tests reproduced tearing). Refuse allocation until drained; writer waits for reader to catch up.
        if (header_->count.load(std::memory_order_acquire) != 0) {
            return nullptr;
        }
        // Not enough space; wrap around to the beginning
        if (readPos > 0) {
            if (capacity_ - writePos >= sizeof(MessageBlock)) {
                // Write a skip marker at the tail
                auto* skip = reinterpret_cast<MessageBlock*>(data_ + writePos);
                skip->size = capacity_ - writePos;
                skip->type = 0xFFFFFFFF;  // Skip marker
            }
            // A tail < sizeof(MessageBlock) cannot hold a skip marker: the reader jumps back to 0 for any
            // residual tail < sizeof(MessageBlock) (read/consume), so wrapping silently here is fine --
            // do not write the 16-byte marker past the end of the data region
            header_->writePos.store(0, std::memory_order_release);
            writePos = 0;

            // Check space again: block [0,totalSize) must not overlap unread region [readPos,capacity), so
            // totalSize <= readPos is required; readPos == totalSize is a valid exact boundary touch
            // (audit P0#4(iii) off-by-one: the original `<=` rejected a legitimate boundary case)
            if (readPos < totalSize) {
                return nullptr;  // Not enough space at the beginning either
            }
        } else {
            return nullptr;
        }
    }

    auto* block = reinterpret_cast<MessageBlock*>(data_ + writePos);
    block->size = size;
    block->type = type;
    block->timestamp = std::chrono::steady_clock::now().time_since_epoch().count();

    return block + 1;  // Return a pointer to the data region
}

void SharedMemoryRingBuffer::commit(size_t size) {
    size_t totalSize = sizeof(MessageBlock) + size;
    size_t writePos = header_->writePos.load(std::memory_order_relaxed);
    size_t newWritePos = writePos + totalSize;

    // Exactly filled to capacity: wrap to 0, not totalSize. totalSize applies only when allocate has
    // already wrapped and the message sits in [0,totalSize); if a tail message exactly fills capacity,
    // totalSize makes the writer jump to totalSize while the reader (consume >=) jumps to 0 -- the ends
    // disagree, so the reader re-reads stale messages from the previous lap in [0,totalSize) and runs past
    // the writer frontier, tearing later messages (same root as audit P0#4(iii), reproduced in testing).
    if (newWritePos >= capacity_) {
        newWritePos = 0;
    }

    header_->writePos.store(newWritePos, std::memory_order_release);
    // release: read() uses an acquire on count to test emptiness, must sync with the block data write
    header_->count.fetch_add(1, std::memory_order_release);
}

bool SharedMemoryRingBuffer::write(const void* data, size_t size, uint32_t type) {
    // audit P0#4(i): allocate+memcpy+commit is not atomic -- concurrent send calls overlap allocations
    // and publish torn data. Hold the write lock throughout; writePos is released only after memcpy
    // completes, so an acquire read sees a complete block.
    std::lock_guard<std::mutex> lock(writeMutex_);
    void* buf = allocate(size, type);
    if (!buf) {
        return false;
    }
    std::memcpy(buf, data, size);
    commit(size);
    return true;
}

bool SharedMemoryRingBuffer::read(ReadResult& result) {
    // Empty/non-empty is decided by count_ (same class as audit P0#4(iii)): after wrapping writePos folds
    // back to a value equal to readPos (e.g. readPos=writePos=2056 with B unread in [0,2056));
    // testing `readPos == writePos` for emptiness would permanently lose published messages. count_ is
    // maintained by commit/consume and skip markers are not counted, so the cases are unambiguous.
    if (header_->count.load(std::memory_order_acquire) == 0) {
        return false;  // Empty
    }
    size_t readPos = header_->readPos.load(std::memory_order_relaxed);
    size_t writePos = header_->writePos.load(std::memory_order_acquire);

    // A residual tail < sizeof(MessageBlock) cannot hold a full message (each block has a 16-byte header),
    // so jump back to 0 and keep reading; otherwise readPos at capacity reads a phantom out-of-bounds block
    if (capacity_ - readPos < sizeof(MessageBlock)) {
        header_->readPos.store(0, std::memory_order_release);
        return read(result);
    }

    auto* block = reinterpret_cast<MessageBlock*>(data_ + readPos);

    // Check for a skip marker
    if (block->type == 0xFFFFFFFF) {
        header_->readPos.store(0, std::memory_order_release);
        return read(result);  // Retry recursively
    }

    result.data = block + 1;
    result.size = block->size;
    result.type = block->type;
    result.timestamp = block->timestamp;

    return true;
}

void SharedMemoryRingBuffer::consume() {
    size_t readPos = header_->readPos.load(std::memory_order_relaxed);
    // Same residual-tail rule as read(): a <16-byte tail has no complete block, jump back to 0
    if (capacity_ - readPos < sizeof(MessageBlock)) {
        header_->readPos.store(0, std::memory_order_release);
        header_->count.fetch_sub(1, std::memory_order_relaxed);
        return;
    }
    auto* block = reinterpret_cast<MessageBlock*>(data_ + readPos);

    if (block->type == 0xFFFFFFFF) {
        header_->readPos.store(0, std::memory_order_release);
    } else {
        size_t totalSize = sizeof(MessageBlock) + block->size;
        size_t newReadPos = readPos + totalSize;
        if (newReadPos >= capacity_) {
            newReadPos = 0;
        }
        header_->readPos.store(newReadPos, std::memory_order_release);
    }

    header_->count.fetch_sub(1, std::memory_order_relaxed);
}

size_t SharedMemoryRingBuffer::available() const {
    size_t writePos = header_->writePos.load(std::memory_order_acquire);
    size_t readPos = header_->readPos.load(std::memory_order_acquire);

    return (writePos >= readPos)
        ? (writePos - readPos)
        : (capacity_ - readPos + writePos);
}

size_t SharedMemoryRingBuffer::writable() const {
    size_t writePos = header_->writePos.load(std::memory_order_acquire);
    size_t readPos = header_->readPos.load(std::memory_order_acquire);

    return (writePos >= readPos)
        ? (capacity_ - writePos + readPos)
        : (readPos - writePos);
}

bool SharedMemoryRingBuffer::isEmpty() const {
    // Same as read(): after wrapping, numeric readPos/writePos equality does not mean empty; trust count_
    return header_->count.load(std::memory_order_acquire) == 0;
}

bool SharedMemoryRingBuffer::isFull() const {
    return writable() < sizeof(MessageBlock) + 64;
}

//==============================================================================
// FlatBufferChannel implementation
//==============================================================================

#ifdef APOLLO_HAS_FLATBUFFERS

FlatBufferChannel::FlatBufferChannel(const std::string& name, size_t capacity)
    : name_(name)
    , ringBuffer_(std::make_unique<SharedMemoryRingBuffer>(name, capacity)) {
}

FlatBufferChannel::~FlatBufferChannel() {
    disconnect();
}

bool FlatBufferChannel::createServer() {
    if (!ringBuffer_->create()) {
        return false;
    }
    server_ = true;
    return true;
}

bool FlatBufferChannel::connect() {
    return ringBuffer_->open();
}

void FlatBufferChannel::disconnect() {
    ringBuffer_->close();
}

bool FlatBufferChannel::send(const void* flatbufferData, size_t size, uint32_t type) {
    // audit P0#4(i): route through write(), where allocate+memcpy+commit is atomic under writeMutex_
    return ringBuffer_->write(flatbufferData, size, type);
}

bool FlatBufferChannel::receive(Message& msg) {
    SharedMemoryRingBuffer::ReadResult result;
    if (!ringBuffer_->read(result)) {
        return false;
    }

    msg.data = static_cast<const uint8_t*>(result.data);
    msg.size = result.size;
    msg.type = result.type;
    msg.timestamp = result.timestamp;

    return true;
}

void FlatBufferChannel::consume() {
    ringBuffer_->consume();
}

#endif // APOLLO_HAS_FLATBUFFERS

} // namespace ipc
} // namespace apollo
