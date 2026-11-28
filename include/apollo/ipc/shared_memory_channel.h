#pragma once

#include <string>
#include <memory>
#include <functional>
#include <atomic>
#include <mutex>
#include <vector>

#ifdef _WIN32
    #include <windows.h>
#else
    #include <sys/mman.h>
    #include <sys/stat.h>
    #include <fcntl.h>
    #include <unistd.h>
#endif

// FlatBuffers headers (optional)
#if __has_include("flatbuffers/flatbuffers.h")
    #include "flatbuffers/flatbuffers.h"
    #define APOLLO_HAS_FLATBUFFERS 1
#endif

namespace apollo {
namespace ipc {

//==============================================================================
// Shared-memory ring buffer - zero-copy access with FlatBuffers
//==============================================================================

class SharedMemoryRingBuffer {
public:
    struct Header {
        std::atomic<size_t> writePos{0};    // write position
        std::atomic<size_t> readPos{0};     // read position
        std::atomic<size_t> count{0};       // message count
        size_t capacity{0};                 // capacity
        uint32_t magic{0};                  // magic number (validation)
    };

    struct MessageBlock {
        uint32_t size;        // data size
        uint32_t type;        // message type
        uint64_t timestamp;   // timestamp
        // actual data follows
    };

    SharedMemoryRingBuffer(const std::string& name, size_t capacity);
    ~SharedMemoryRingBuffer();

    // Create / open
    bool create();
    bool open();
    void close();
    bool isValid() const { return data_ != nullptr; }

    // Write (returns a pointer to the write position, can write FlatBuffers directly)
    void* allocate(size_t size, uint32_t type = 0);
    void commit(size_t size);  // commit the write

    // Atomic write: allocate+memcpy+commit holds writeMutex_ throughout
    // (audit P0#4) — concurrent sends with overlapping allocation / torn
    // publication are serialized; the write pointer is released only after
    // the memcpy completes, so a reader acquire-reading it sees complete
    // data. Cross-process concurrent producers are outside this guarantee
    // (the channel assumes a single producer). Single-writer callers may
    // use allocate/commit directly.
    bool write(const void* data, size_t size, uint32_t type = 0);

    // Read (returns a data pointer, can access as FlatBuffers directly)
    struct ReadResult {
        const void* data;
        size_t size;
        uint32_t type;
        uint64_t timestamp;
    };
    bool read(ReadResult& result);
    void consume();  // call after consuming

    // State
    size_t available() const;      // readable bytes
    size_t writable() const;       // writable bytes
    bool isEmpty() const;
    bool isFull() const;
    size_t capacity() const { return header_ ? header_->capacity : 0; }
    size_t count() const { return header_ ? header_->count.load() : 0; }

    // Raw access
    void* data() { return data_; }
    const void* data() const { return data_; }

private:
    std::string name_;
    size_t capacity_;
    size_t totalSize_;  // includes header

#ifdef _WIN32
    HANDLE handle_{nullptr};
#else
    int fd_{-1};
#endif

    Header* header_{nullptr};
    uint8_t* data_{nullptr};
    bool owner_{false};  // whether this instance is the creator
    std::mutex writeMutex_;  // serializes allocate+memcpy+commit (audit P0#4)
};

//==============================================================================
// FlatBuffers-specific adapter
//==============================================================================

#ifdef APOLLO_HAS_FLATBUFFERS

class FlatBufferChannel {
public:
    FlatBufferChannel(const std::string& name, size_t capacity = 1024 * 1024);
    ~FlatBufferChannel();

    // Create the server end (creates shared memory)
    bool createServer();

    // Connect to the server end (opens shared memory)
    bool connect();

    // Disconnect
    void disconnect();

    //======================================================================
    // Send FlatBuffers messages (zero-copy)
    //======================================================================

    // Approach 1: atomically write into shared memory after building
    // (audit P0#4① same class: the original implementation allocated by
    // sizeof(uoffset_t) but memcpy'd the whole buffer; the block header
    // size and writePos step were mismatched; switched to write() which
    // holds the lock atomically and keeps bookkeeping consistent)
    template<typename BuilderFunc>
    bool send(BuilderFunc builder) {
        flatbuffers::FlatBufferBuilder fbb;
        builder(fbb);
        return ringBuffer_->write(fbb.GetBufferPointer(), fbb.GetSize(), 0);
    }

    // Approach 2: send a pre-built FlatBuffer
    bool send(const void* flatbufferData, size_t size, uint32_t type = 0);

    // Approach 3: build directly using a Builder
    template<typename T>
    bool send(const T& root, uint32_t type = 0);

    //======================================================================
    // Receive FlatBuffers messages (zero-copy access)
    //======================================================================

    // Read and return a FlatBuffers data pointer (no copy needed!)
    struct Message {
        const uint8_t* data;      // directly points at the FlatBuffer in shared memory
        size_t size;
        uint32_t type;
        uint64_t timestamp;
    };

    bool receive(Message& msg);
    void consume();  // call after consuming

    // Type-safe receive
    template<typename T>
    const T* receiveAs() {
        Message msg;
        if (!receive(msg)) return nullptr;
        return flatbuffers::GetRoot<T>(msg.data);
    }

    //======================================================================
    // Iterator pattern (traverse all messages)
    //======================================================================

    template<typename Func>
    void forEach(Func func) {
        while (!ringBuffer_->isEmpty()) {
            SharedMemoryRingBuffer::ReadResult result;
            if (ringBuffer_->read(result)) {
                func(result.data, result.size, result.type);
                ringBuffer_->consume();
            } else {
                break;
            }
        }
    }

    //======================================================================
    // State
    //======================================================================

    size_t availableCount() const { return ringBuffer_->count(); }
    size_t availableBytes() const { return ringBuffer_->available(); }
    bool isConnected() const { return ringBuffer_->isValid(); }

private:
    std::string name_;
    std::unique_ptr<SharedMemoryRingBuffer> ringBuffer_;
    bool server_{false};
};

#endif // APOLLO_HAS_FLATBUFFERS

//==============================================================================
// Example: game-server scenario
//==============================================================================

#if 0  // example code (not compiled)

// Define a FlatBuffers schema
namespace game {

// player.fbs
struct PlayerState {
    id: uint64_t;
    x: float;
    y: float;
    z: float;
    hp: int32_t;
    mp: int32_t;
    state: uint8_t;
}

// Usage example
void example() {
    // Server (battle process)
    FlatBufferChannel server("battle_shm", 2 * 1024 * 1024);
    server.createServer();

    // Client (world process)
    FlatBufferChannel client("battle_shm");
    client.connect();

    // Send a player state update (zero-copy!)
    flatbuffers::FlatBufferBuilder fbb;
    auto player = CreatePlayerState(fbb,
        12345,      // id
        100.0f,     // x
        200.0f,     // y
        300.0f,     // z
        100,        // hp
        50,         // mp
        1           // state
    );
    fbb.Finish(player);

    client.send(fbb.GetBufferPointer(), fbb.GetSize(), 1);

    // Receive (zero-copy! accessed directly in shared memory)
    FlatBufferChannel::Message msg;
    if (client.receive(msg)) {
        auto playerState = flatbuffers::GetRoot<PlayerState>(msg.data);
        std::cout << "Player " << playerState->id()
                  << " at (" << playerState->x() << ", " << playerState->y() << ")\n";
        client.consume();  // finish reading
    }
}

} // namespace game

#endif

} // namespace ipc
} // namespace apollo
