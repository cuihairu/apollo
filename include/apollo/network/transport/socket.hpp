#pragma once

#include "net_common.hpp"
#include <vector>
#include <queue>
#include <cstring>

// Platform specific headers are already included in net_common.hpp

namespace apollo::net {

/// Buffer size
constexpr size_t NET_BUFFER_SIZE = 64 * 1024;

/// Socket wrapper for networking
class Socket {
public:
    Socket();
    explicit Socket(socket_t sockfd, const NetAddress& addr);
    ~Socket();

    // No copy, move allowed
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept;
    Socket& operator=(Socket&& other) noexcept;

    /// Create a TCP socket
    bool CreateTCP();

    /// Create a UDP socket
    bool CreateUDP();

    /// Bind an address
    bool Bind(const NetAddress& addr);

    /// Listen for connections
    bool Listen(int backlog = 128);

    /// Accept a connection
    std::unique_ptr<Socket> Accept();

    /// Connect to a server
    bool Connect(const NetAddress& addr);

    /// Send data
    NetError Send(const void* data, size_t len, size_t& sent);

    /// Receive data
    NetError Receive(void* buffer, size_t len, size_t& received);

    /// Send data (fully)
    bool SendAll(const void* data, size_t len);

    /// Receive data (fully)
    bool ReceiveAll(void* buffer, size_t len);

    /// Close the socket
    void Close();

    /// Set non-blocking mode
    bool SetNonBlocking(bool nonBlocking);

    /// Set TCP_NODELAY
    bool SetTcpNoDelay(bool noDelay);

    /// Set SO_REUSEADDR
    bool SetReuseAddr(bool reuse);

    /// Set the receive buffer size
    bool SetRecvBufferSize(size_t size);

    /// Set the send buffer size
    bool SetSendBufferSize(size_t size);

    /// Get the local address
    NetAddress GetLocalAddress() const;

    /// Get the remote address
    NetAddress GetRemoteAddress() const;

    /// Get the socket file descriptor
    socket_t GetFd() const { return sockfd_; }

    /// Whether valid
    bool IsValid() const { return sockfd_ != INVALID_SOCKET; }

    /// Whether connected (TCP only)
    bool IsConnected() const { return connected_; }

    /// Get the error code
    int GetLastError() const;

    /// Get the error message
    std::string GetErrorString() const;

private:
    socket_t sockfd_ = INVALID_SOCKET;
    NetAddress localAddr_;
    NetAddress remoteAddr_;
    bool connected_ = false;
};

/// Data buffer
class Buffer {
public:
    Buffer() = default;
    explicit Buffer(size_t capacity) : buffer_(capacity) {}

    /// Write data
    void Write(const void* data, size_t len) {
        if (writePos_ + len > buffer_.size()) {
            buffer_.resize(writePos_ + len);
        }
        std::memcpy(buffer_.data() + writePos_, data, len);
        writePos_ += len;
    }

    /// Read data
    size_t Read(void* data, size_t len) {
        size_t readable = GetReadableSize();
        if (len > readable) {
            len = readable;
        }
        if (len > 0) {
            std::memcpy(data, buffer_.data() + readPos_, len);
            readPos_ += len;

            // When everything has been read, reset the positions
            if (readPos_ == writePos_) {
                readPos_ = 0;
                writePos_ = 0;
            }
        }
        return len;
    }

    /// Peek at data (does not advance the read position)
    const void* Peek(size_t offset = 0) const {
        return buffer_.data() + readPos_ + offset;
    }

    /// Discard data
    void Discard(size_t len) {
        size_t readable = GetReadableSize();
        if (len > readable) {
            len = readable;
        }
        readPos_ += len;

        if (readPos_ == writePos_) {
            readPos_ = 0;
            writePos_ = 0;
        }
    }

    /// Compact the buffer (move unread data to the front)
    void Compact() {
        if (readPos_ > 0) {
            size_t readable = GetReadableSize();
            if (readable > 0) {
                std::memmove(buffer_.data(), buffer_.data() + readPos_, readable);
            }
            readPos_ = 0;
            writePos_ = readable;
        }
    }

    /// Number of readable bytes
    size_t GetReadableSize() const {
        return writePos_ - readPos_;
    }

    /// Readable data pointer (starting at readPos_)
    const void* Data() const {
        return buffer_.empty() ? nullptr : (buffer_.data() + readPos_);
    }

    /// Readable data length (same as GetReadableSize)
    size_t Size() const {
        return GetReadableSize();
    }

    /// Number of writable bytes
    size_t GetWritableSize() const {
        return buffer_.size() - writePos_;
    }

    /// Ensure enough writable space
    void EnsureWritable(size_t needed) {
        if (GetWritableSize() < needed) {
            Compact();
            if (GetWritableSize() < needed) {
                buffer_.resize(writePos_ + needed);
            }
        }
    }

    /// Clear the buffer
    void Clear() {
        readPos_ = 0;
        writePos_ = 0;
    }

    /// Get the buffer capacity
    size_t GetCapacity() const {
        return buffer_.size();
    }

    /// Get the data pointer
    const char* GetData() const {
        return buffer_.data();
    }

private:
    std::vector<char> buffer_;
    size_t readPos_ = 0;
    size_t writePos_ = 0;
};

}  // namespace apollo::net
