#pragma once

// ========== Platform-specific headers (must come first) ==========
#ifdef _WIN32
    #ifndef _WINSOCKAPI_
        #define _WINSOCKAPI_    // prevent winsock.h inclusion
    #endif
    #include <winsock2.h>
    #include <mswsock.h>
    #include <ws2tcpip.h>

    #ifndef SOCKET_TYPE
    typedef SOCKET socket_t;
    #define INVALID_SOCKET_VALUE INVALID_SOCKET
    #define SOCKET_ERROR_VALUE SOCKET_ERROR
    #endif

    using socklen_t = int;
    using ssize_t = SSIZE_T;

#else // Linux/macOS
    // Ensure the full timespec definition is available on POSIX systems
    #if defined(__APPLE__) || defined(__linux__)
        #ifndef _POSIX_C_SOURCE
            #define _POSIX_C_SOURCE 200809L
        #endif
    #endif

    #include <time.h>
    #include <sys/socket.h>
    #if defined(__linux__)
        #include <sys/epoll.h>
    #elif defined(__APPLE__)
        #include <sys/event.h>
    #endif
    #include <netinet/in.h>
    #include <netinet/tcp.h>
    #include <arpa/inet.h>
    #include <fcntl.h>
    #include <unistd.h>
    #include <errno.h>
    #include <string.h>

    typedef int socket_t;
    #define INVALID_SOCKET_VALUE -1
    #define SOCKET_ERROR_VALUE -1
    #define closesocket close
    #define SD_BOTH SHUT_RDWR

#endif // _WIN32

#include "apollo/net/net.h"
#include <atomic>
#include <chrono>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <queue>
#include <unordered_map>
#include <functional>
#include <cstring>  // For std::memcpy, std::memmove

namespace apollo {
namespace net {
namespace adapters {

/**
 * @brief Native network backend identifier
 */
constexpr const char* NATIVE_BACKEND = "native";

// ========== Network error codes ==========

enum class NativeErrorCode : int32_t {
    Success = 0,
    InvalidSocket = -1,
    BindFailed = -2,
    ListenFailed = -3,
    AcceptFailed = -4,
    ConnectFailed = -5,
    SendFailed = -6,
    RecvFailed = -7,
    WouldBlock = -100,      // non-blocking mode: operation must be retried
    ConnectionClosed = -101,
    ConnectionReset = -102,
};

/**
 * @brief Get the error description
 */
inline const char* getErrorString(NativeErrorCode code) {
    switch (code) {
        case NativeErrorCode::Success: return "Success";
        case NativeErrorCode::InvalidSocket: return "Invalid socket";
        case NativeErrorCode::BindFailed: return "Bind failed";
        case NativeErrorCode::ListenFailed: return "Listen failed";
        case NativeErrorCode::AcceptFailed: return "Accept failed";
        case NativeErrorCode::ConnectFailed: return "Connect failed";
        case NativeErrorCode::SendFailed: return "Send failed";
        case NativeErrorCode::RecvFailed: return "Receive failed";
        case NativeErrorCode::WouldBlock: return "Operation would block";
        case NativeErrorCode::ConnectionClosed: return "Connection closed";
        case NativeErrorCode::ConnectionReset: return "Connection reset";
        default: return "Unknown error";
    }
}

/**
 * @brief Get the last network error
 */
inline int getLastNetError() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

// ========== Socket utility functions ==========

// Syscall wrappers (avoid clashing with class method names)
namespace syscalls {
    inline ssize_t sys_send(socket_t sock, const char* buf, size_t len, int flags) {
#ifdef _WIN32
        return ::send(sock, buf, static_cast<int>(len), flags);
#elif defined(MSG_NOSIGNAL)
        // MSG_NOSIGNAL: after the peer closes, a write returns EPIPE instead
        // of SIGPIPE killing the host process (audit C3 unified
        // broken-pipe policy — all three call sites go through this wrapper)
        return send(sock, buf, len, flags | MSG_NOSIGNAL);
#else
        return send(sock, buf, len, flags);
#endif
    }
    inline ssize_t sys_recv(socket_t sock, char* buf, size_t len, int flags) {
#ifdef _WIN32
        return ::recv(sock, buf, static_cast<int>(len), flags);
#else
        return recv(sock, buf, len, flags);
#endif
    }
    inline int sys_connect(socket_t sock, const struct sockaddr* addr, socklen_t len) {
#ifdef _WIN32
        return ::connect(sock, addr, len);
#else
        return connect(sock, addr, len);
#endif
    }
    inline int sys_close(socket_t sock) {
#ifdef _WIN32
        return ::closesocket(sock);
#else
        return close(sock);
#endif
    }
}

/**
 * @brief Initialize the network library
 */
inline bool initNetwork() {
#ifdef _WIN32
    WSADATA wsaData;
    return WSAStartup(MAKEWORD(2, 2), &wsaData) == 0;
#else
    return true; // Linux needs no initialization
#endif
}

/**
 * @brief Clean up the network library
 */
inline void cleanupNetwork() {
#ifdef _WIN32
    WSACleanup();
#endif
}

/**
 * @brief Create a non-blocking TCP socket
 */
inline socket_t createNonBlockingSocket() {
    socket_t sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET_VALUE) {
        return INVALID_SOCKET_VALUE;
    }

#ifdef _WIN32
    u_long mode = 1;
    ioctlsocket(sock, FIONBIO, &mode);
#else
    int flags = fcntl(sock, F_GETFL, 0);
    fcntl(sock, F_SETFL, flags | O_NONBLOCK);
#endif

    // Set SO_LINGER
    struct linger linger;
    linger.l_onoff = 1;
    linger.l_linger = 0;
    setsockopt(sock, SOL_SOCKET, SO_LINGER, (char*)&linger, sizeof(linger));

    // Disable the Nagle algorithm
    int flag = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, (char*)&flag, sizeof(flag));

    return sock;
}

/**
 * @brief Set socket options
 */
inline bool setSocketOptions(socket_t sock, bool noDelay = true,
                             int recvBufSize = 0, int sendBufSize = 0) {
    if (sock == INVALID_SOCKET_VALUE) return false;

    // Disable the Nagle algorithm
    if (noDelay) {
        int flag = 1;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, (char*)&flag, sizeof(flag));
    }

    // Set the receive buffer size
    if (recvBufSize > 0) {
        setsockopt(sock, SOL_SOCKET, SO_RCVBUF, (char*)&recvBufSize, sizeof(recvBufSize));
    }

    // Set the send buffer size
    if (sendBufSize > 0) {
        setsockopt(sock, SOL_SOCKET, SO_SNDBUF, (char*)&sendBufSize, sizeof(sendBufSize));
    }

    return true;
}

/**
 * @brief Get the current time (milliseconds)
 */
inline uint64_t getCurrentTimeMs() {
    auto now = std::chrono::steady_clock::now();
    auto duration = now.time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
}

// ========== Buffer management ==========

/**
 * @brief Network buffer
 */
class NetBuffer {
public:
    static constexpr size_t DEFAULT_SIZE = 8192;
    static constexpr size_t MAX_SIZE = 64 * 1024;

    NetBuffer() : readPos_(0), writePos_(0) {
        buffer_.resize(DEFAULT_SIZE);
    }

    explicit NetBuffer(size_t size) : readPos_(0), writePos_(0) {
        buffer_.resize(size);
    }

    ~NetBuffer() = default;

    // Write data
    bool write(const char* data, size_t length) {
        ensureSpace(length);

        if (writePos_ + length <= buffer_.size()) {
            std::memcpy(buffer_.data() + writePos_, data, length);
            writePos_ += length;
        } else {
            // Needs to wrap around to the start
            size_t firstPart = buffer_.size() - writePos_;
            std::memcpy(buffer_.data() + writePos_, data, firstPart);
            size_t secondPart = length - firstPart;
            std::memcpy(buffer_.data(), data + firstPart, secondPart);
            writePos_ = secondPart;
        }
        return true;
    }

    // Read data
    size_t read(char* data, size_t length) {
        size_t readable = readableBytes();
        if (length > readable) length = readable;

        if (readPos_ + length <= buffer_.size()) {
            std::memcpy(data, buffer_.data() + readPos_, length);
            readPos_ += length;
        } else {
            size_t firstPart = buffer_.size() - readPos_;
            std::memcpy(data, buffer_.data() + readPos_, firstPart);
            size_t secondPart = length - firstPart;
            std::memcpy(data + firstPart, buffer_.data(), secondPart);
            readPos_ = secondPart;
        }

        return length;
    }

    // Peek at data (without moving the read pointer)
    size_t peek(char* data, size_t length) const {
        size_t readable = readableBytes();
        if (length > readable) length = readable;

        if (readPos_ + length <= buffer_.size()) {
            std::memcpy(data, buffer_.data() + readPos_, length);
        } else {
            size_t firstPart = buffer_.size() - readPos_;
            std::memcpy(data, buffer_.data() + readPos_, firstPart);
            size_t secondPart = length - firstPart;
            std::memcpy(data + firstPart, buffer_.data(), secondPart);
        }

        return length;
    }

    // Skip the given number of bytes
    void skip(size_t length) {
        size_t readable = readableBytes();
        if (length > readable) length = readable;
        readPos_ = (readPos_ + length) % buffer_.size();
    }

    // Number of readable bytes
    size_t readableBytes() const {
        if (writePos_ >= readPos_) {
            return writePos_ - readPos_;
        }
        return buffer_.size() - readPos_ + writePos_;
    }

    // Number of writable bytes
    size_t writableBytes() const {
        return buffer_.size() - readableBytes() - 1;
    }

    // Ensure enough space is available
    void ensureSpace(size_t required) {
        if (writableBytes() >= required) return;

        // Try moving data to the start
        compact();

        // If still not enough, grow the buffer
        if (writableBytes() < required) {
            size_t newSize = buffer_.size() * 2;
            while (newSize - readableBytes() - 1 < required) {
                newSize *= 2;
            }
            if (newSize > MAX_SIZE) {
                newSize = MAX_SIZE;
            }
            resize(newSize);
        }
    }

    // Reset the buffer
    void reset() {
        readPos_ = 0;
        writePos_ = 0;
    }

    // Buffer capacity
    size_t capacity() const { return buffer_.size(); }

private:
    void compact() {
        if (readPos_ == 0) return;

        size_t readable = readableBytes();
        if (readable == 0) {
            readPos_ = 0;
            writePos_ = 0;
            return;
        }

        if (writePos_ > readPos_) {
            std::memmove(buffer_.data(), buffer_.data() + readPos_, readable);
        } else {
            std::vector<char> temp(readable);
            peek(temp.data(), readable);
            std::memcpy(buffer_.data(), temp.data(), readable);
        }

        readPos_ = 0;
        writePos_ = readable;
    }

    void resize(size_t newSize) {
        std::vector<char> newBuffer(newSize);
        size_t readable = readableBytes();
        peek(newBuffer.data(), readable);
        buffer_ = std::move(newBuffer);
        readPos_ = 0;
        writePos_ = readable;
    }

    std::vector<char> buffer_;
    size_t readPos_;
    size_t writePos_;
};

// ========== Forward declarations ==========

class NativeConnection;
class NativeListener;
class NativeNetworkManager;

/**
 * @brief Packet handler callback
 */
using PacketHandler = std::function<void(NativeConnection*, const char*, uint32_t)>;

/**
 * @brief Connection event callbacks
 */
struct ConnectionCallbacks {
    std::function<void(NativeConnection*)> onConnected;
    std::function<void(NativeConnection*)> onDisconnected;
    std::function<void(NativeConnection*, const char*, uint32_t)> onData;
    std::function<void(NativeConnection*, int32_t)> onError;

    ConnectionCallbacks() = default;
};

/**
 * @brief Native network connection implementation
 */
class NativeConnection : public Connection {
public:
    NativeConnection(socket_t sock, uint64_t connId,
                     const std::string& remoteAddr, uint16_t remotePort);
    ~NativeConnection() override;

    // Connection interface implementation
    bool isConnected() const override;
    ConnectionState getState() const override;
    int32_t send(const char* data, uint32_t length) override;
    bool sendAsync(const char* data, uint32_t length) override;
    void disconnect(const char* reason) override;
    void close() override;

    const std::string& getRemoteAddress() const override;
    uint16_t getRemotePort() const override;
    const std::string& getLocalAddress() const override;
    uint16_t getLocalPort() const override;
    uint64_t getConnectionId() const override;

    void* getUserData() const override;
    void setUserData(void* data) override;

    uint64_t getLastActiveTime() const override;
    uint64_t getConnectTime() const override;
    uint64_t getSentBytes() const override;
    uint64_t getReceivedBytes() const override;

    // Native interface
    socket_t getSocket() const { return socket_; }
    NetBuffer& getRecvBuffer() { return recvBuffer_; }
    NetBuffer& getSendBuffer() { return sendBuffer_; }

    void setPacketHandler(PacketHandler handler) { packetHandler_ = std::move(handler); }
    void setConnectionCallbacks(const ConnectionCallbacks& callbacks) { callbacks_ = callbacks; }

    bool handleRecv();
    bool handleSend();

    void markForClose() { shouldClose_ = true; }
    bool shouldClose() const { return shouldClose_; }

    void updateActiveTime() { lastActiveTime_ = getCurrentTimeMs(); }

private:
    socket_t socket_;
    uint64_t connectionId_;
    std::string remoteAddress_;
    std::string localAddress_;
    uint16_t remotePort_;
    uint16_t localPort_;

    void* userData_;
    uint64_t connectTime_;
    uint64_t lastActiveTime_;
    uint64_t sentBytes_;
    uint64_t receivedBytes_;

    NetBuffer recvBuffer_;
    NetBuffer sendBuffer_;
    std::mutex sendMutex_;
    std::queue<std::vector<char>> sendQueue_;

    PacketHandler packetHandler_;
    ConnectionCallbacks callbacks_;

    std::atomic<bool> shouldClose_;
    ConnectionState state_;
};

/**
 * @brief Native session implementation
 */
class NativeSession : public Session {
public:
    explicit NativeSession(NativeConnection* conn);
    ~NativeSession() override;

    // Session interface implementation
    void onEstablish(Connection* connection) override;
    void onTerminate(TerminateReason reason) override;
    uint32_t onRecv(const char* data, uint32_t length) override;
    void onError(int32_t errorCode, const char* errorMsg) override;

    uint64_t getSessionId() const override;
    Connection* getConnection() const override;
    void setConnection(Connection* connection) override;

    bool isActive() const override;
    void updateHeartbeat() override;
    uint64_t getLastHeartbeat() const override;
    bool isTimeout(uint64_t currentTime, uint64_t timeoutMs) const override;

protected:
    virtual void handleEstablish() {}
    virtual void handleTerminate(TerminateReason reason) { (void)reason; }
    virtual uint32_t handlePacket(const char* data, uint32_t length) { (void)data; (void)length; return length; }
    virtual void handleError(int32_t errorCode, const char* errorMsg) { (void)errorCode; (void)errorMsg; }

private:
    static uint64_t generateSessionId();

    NativeConnection* connection_;
    uint64_t sessionId_;
    uint64_t lastHeartbeat_;
    bool active_;
};

/**
 * @brief Native packet parser
 */
class NativePacketParser {
public:
    struct ParseResult {
        bool isValid;
        const char* data;
        uint32_t length;

        static ParseResult valid(const char* d, uint32_t l) {
            return {true, d, l};
        }
        static ParseResult invalid() {
            return {false, nullptr, 0};
        }
        static ParseResult needMore() {
            return {false, nullptr, 0};
        }
    };

    NativePacketParser() = default;
    virtual ~NativePacketParser() = default;

    /**
     * @brief Parse a packet
     * @return >0 the full packet length, 0 more data needed, <0 error
     */
    virtual int32_t parse(const char* data, uint32_t length) = 0;

    /**
     * @brief Get the packet header size
     */
    virtual uint32_t getHeaderSize() const = 0;
};

/**
 * @brief Default length-prefix packet parser
 */
class LengthPrefixPacketParser : public NativePacketParser {
public:
    explicit LengthPrefixPacketParser(uint32_t maxPacketSize = 64 * 1024)
        : maxPacketSize_(maxPacketSize) {}

    int32_t parse(const char* data, uint32_t length) override {
        if (length < sizeof(uint32_t)) return 0; // more data needed

        // The length header is assembled byte by byte in big-endian (same
        // encoding as SessionHelper::sendPacket; audit M4 same-pattern
        // remnant — the live handleRecv path was fixed, this class is the
        // public-API-face copy): a reinterpret_cast raw read in native byte
        // order is both an alignment/aliasing UB and, on little-endian
        // machines, mutually exclusive with the sender's big-endian frame
        // length (cross-end misread of the frame length).
        const auto* headerBytes = reinterpret_cast<const unsigned char*>(data);
        const uint32_t packetLen =
            (static_cast<uint32_t>(headerBytes[0]) << 24) |
            (static_cast<uint32_t>(headerBytes[1]) << 16) |
            (static_cast<uint32_t>(headerBytes[2]) << 8) |
            static_cast<uint32_t>(headerBytes[3]);

        if (packetLen > maxPacketSize_) {
            return -1; // packet too large, error
        }

        // Subtraction-based check guards against wraparound (length ≥ header
        // size is already guaranteed above; the additive form can wrap back
        // to a small value on 32-bit size_t when 4+ approaches the cap).
        if (length - sizeof(uint32_t) < packetLen) {
            return 0; // data incomplete
        }

        return static_cast<int32_t>(sizeof(uint32_t) + packetLen);
    }

    uint32_t getHeaderSize() const override { return sizeof(uint32_t); }

private:
    uint32_t maxPacketSize_;
};

/**
 * @brief Native session factory
 */
class NativeSessionFactory {
public:
    virtual ~NativeSessionFactory() = default;
    virtual NativeSession* createSession(NativeConnection* connection) = 0;
};

/**
 * @brief Generic session factory template
 */
template <typename SessionType>
class TemplateNativeSessionFactory : public NativeSessionFactory {
public:
    NativeSession* createSession(NativeConnection* connection) override {
        return new SessionType(connection);
    }
};

/**
 * @brief Native listener implementation
 */
class NativeListener : public Listener {
public:
    NativeListener();
    ~NativeListener() override;

    // Listener interface implementation
    bool start(const std::string& ip, uint16_t port) override;
    bool stop() override;
    bool isRunning() const override;

    const std::string& getListenAddress() const override { return listenAddress_; }
    uint16_t getListenPort() const override { return listenPort_; }

    uint32_t getConnectionCount() const override;
    uint32_t getMaxConnections() const override { return maxConnections_; }
    void setMaxConnections(uint32_t maxConn) override { maxConnections_ = maxConn; }

    void setSessionFactory(SessionFactoryPtr factory) override;
    void setPacketParser(PacketParserPtr parser) override;
    void setCallbacks(const ListenerCallbacks& callbacks) override;

    bool disconnectConnection(uint64_t connectionId, const char* reason) override;
    uint32_t disconnectAll(const char* reason) override;
    ConnectionPtr getConnection(uint64_t connectionId) const override;

    void setNoDelay(bool enable) override { noDelay_ = enable; }
    void setRecvBufferSize(int32_t size) override { recvBufferSize_ = size; }
    void setSendBufferSize(int32_t size) override { sendBufferSize_ = size; }

    // Native interface
    socket_t getListenSocket() const { return listenSocket_; }
    bool handleAccept();

    void setNativeSessionFactory(NativeSessionFactory* factory) {
        nativeSessionFactory_ = factory;
    }

    void onConnectionClosed(NativeConnection* conn);

private:
    socket_t listenSocket_;
    std::string listenAddress_;
    uint16_t listenPort_;

    uint32_t maxConnections_;
    std::atomic<uint32_t> currentConnections_;
    std::unordered_map<uint64_t, std::shared_ptr<NativeConnection>> connections_;
    mutable std::mutex connectionsMutex_;

    SessionFactoryPtr apolloSessionFactory_;
    NativeSessionFactory* nativeSessionFactory_;
    PacketParserPtr packetParser_;
    std::shared_ptr<NativePacketParser> nativePacketParser_;
    ListenerCallbacks callbacks_;

    bool noDelay_;
    int32_t recvBufferSize_;
    int32_t sendBufferSize_;
    bool running_;

    std::atomic<uint64_t> nextConnectionId_;
};

/**
 * @brief Native connector implementation
 */
class NativeConnector : public Connector {
public:
    NativeConnector();
    ~NativeConnector() override;

    // Connector interface implementation
    int32_t connect(const ConnectConfig& config) override;
    int32_t connect(const std::string& host, uint16_t port) override;
    int32_t reconnect() override;
    void disconnect() override;
    void stop() override;

    ConnectorState getState() const override { return state_; }
    ConnectionPtr getConnection() const override { return connection_; }
    const ConnectConfig& getConfig() const override { return config_; }
    void updateConfig(const ConnectConfig& config) override { config_ = config; }

    void setCallbacks(const ConnectorCallbacks& callbacks) override;
    void setPacketParser(PacketParserPtr parser) override;

    bool isConnected() const override;
    bool isConnecting() const override;

    // Native interface
    bool handleConnect();
    socket_t getSocket() const { return socket_; }

private:
    void setState(ConnectorState state) { state_ = state; }
    void setConnection(std::shared_ptr<NativeConnection> conn) {
        connection_ = std::move(conn);
    }

    socket_t socket_;
    std::shared_ptr<NativeConnection> connection_;
    PacketParserPtr packetParser_;
    std::shared_ptr<NativePacketParser> nativePacketParser_;
    ConnectorCallbacks callbacks_;

    ConnectConfig config_;
    ConnectorState state_;
    std::atomic<uint64_t> nextConnectionId_;
};

/**
 * @brief Native network manager implementation
 */
class NativeNetworkManager : public NetworkManager {
public:
    NativeNetworkManager();
    ~NativeNetworkManager() override;

    // NetworkManager interface implementation
    bool initialize(const NetworkConfig& config) override;
    bool start() override;
    void stop() override;
    bool isRunning() const override { return running_; }
    void update() override;

    ListenerPtr createListener(const std::string& name) override;
    ListenerPtr getListener(const std::string& name) const override;
    bool removeListener(const std::string& name) override;
    void removeAllListeners() override;

    ConnectorPtr createConnector(const std::string& name) override;
    ConnectorPtr getConnector(const std::string& name) const override;
    bool removeConnector(const std::string& name) override;
    void removeAllConnectors() override;

    ConnectionPtr getConnection(uint64_t connectionId) const override;
    bool disconnectConnection(uint64_t connectionId, const char* reason) override;
    uint32_t broadcast(const char* data, uint32_t length,
                       const std::vector<uint64_t>& excludeIds) override;

    NetworkStats getStats() const override;
    void resetStats() override;
    const NetworkConfig& getConfig() const override { return config_; }

    // Native interface
    void addConnection(std::shared_ptr<NativeConnection> conn);
    void removeConnection(uint64_t connectionId);
    std::shared_ptr<NativeConnection> getNativeConnection(uint64_t connectionId) const;

private:
    // IO threads
    void ioThreadProc();
    bool processEvents(int timeoutMs);

    NetworkConfig config_;
    mutable NetworkStats stats_;

    std::unordered_map<std::string, std::shared_ptr<NativeListener>> listeners_;
    std::unordered_map<std::string, std::shared_ptr<NativeConnector>> connectors_;
    std::unordered_map<uint64_t, std::shared_ptr<NativeConnection>> connections_;
    mutable std::mutex mutex_;

    std::vector<std::thread> ioThreads_;
    std::atomic<bool> running_;
    uint32_t threadCount_;

#ifdef _WIN32
    HANDLE ioPort_;
    std::vector<HANDLE> events_;
#else
    int epollFd_;
#endif
};

/**
 * @brief Native adapter entry point
 */
class NativeAdapter {
public:
    static NetworkManagerPtr createManager();
    static bool initialize();
    static void shutdown();
    static std::string getVersion();
};

} // namespace adapters
} // namespace net
} // namespace apollo
