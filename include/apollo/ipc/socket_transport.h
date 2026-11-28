#pragma once

#include "apollo/ipc/channel.h"
#include <atomic>
#include <thread>
#include <queue>
#include <mutex>
#include <condition_variable>

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    using socket_t = SOCKET;
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <netinet/tcp.h>
    #include <arpa/inet.h>
    #include <netdb.h>
    #include <fcntl.h>
    #include <unistd.h>
    #define INVALID_SOCKET -1
    #define SOCKET_ERROR -1
    using socket_t = int;
#endif

namespace apollo {
namespace ipc {

//==============================================================================
// Socket transport base class
//==============================================================================

class SocketTransport : public ITransport {
public:
    SocketTransport(const ChannelConfig& config);
    ~SocketTransport() override;

    // ITransport interface
    bool connect(const std::string& address) override;
    bool disconnect() override;
    bool isConnected() const override;

    bool send(const void* data, size_t size) override;
    size_t receive(void* buffer, size_t size) override;

    void sendAsync(std::vector<uint8_t> data,
                   std::function<void(bool)> callback) override;
    void receiveAsync(std::function<void(std::vector<uint8_t>)> callback) override;

    ChannelState getState() const override { return state_; }
    std::string getLastError() const override { return lastError_; }
    int getFd() const override { return static_cast<int>(socket_); }

    // Capacity queries
    size_t getAvailable() const override;
    size_t getWritable() const override;

    // Socket-specific methods
    bool setNonBlocking(bool enable);
    bool setTcpNoDelay(bool enable);
    bool setKeepAlive(bool enable, uint32_t idleSec = 60, uint32_t intervalSec = 5);

    // Address info
    std::string getLocalAddress() const;
    std::string getRemoteAddress() const;
    uint16_t getLocalPort() const;
    uint16_t getRemotePort() const;

protected:
    bool createSocket();
    void closeSocket();
    bool setSocketOptions();

    // Receive a complete message (handles fragmentation)
    bool receiveMessage(std::vector<uint8_t>& buffer);

    ChannelConfig config_;
    socket_t socket_{INVALID_SOCKET};
    std::atomic<ChannelState> state_{ChannelState::Disconnected};
    std::string lastError_;

    // Send/receive buffers
    std::queue<std::vector<uint8_t>> sendQueue_;
    std::mutex sendMutex_;

    // Async I/O thread
    std::thread ioThread_;
    std::atomic<bool> ioRunning_{false};
    void ioThreadFunc();

    // Message framing
    struct MessageHeader {
        uint32_t magic;      // magic number
        uint32_t size;       // body size
        uint32_t type;       // message type
        uint32_t sequence;   // sequence number
    };
    static constexpr uint32_t MESSAGE_MAGIC = 0x4D534747;  // "MSGG"
};

//==============================================================================
// TCP socket transport (cross-server / LAN)
//==============================================================================

class TcpSocketTransport : public SocketTransport {
public:
    TcpSocketTransport(const ChannelConfig& config);

    // Connect as a client
    bool connect(const std::string& address) override;

    // Act as a server
    bool bind(const std::string& address, uint16_t port);
    bool listen(int backlog = 128);
    std::unique_ptr<ITransport> accept();

    // TCP-specific
    bool setLinger(bool enable, int seconds = 0);
    bool setReuseAddr(bool enable);
    bool setReusePort(bool enable);
};

//==============================================================================
// Unix socket transport (local machine, Linux/Mac)
//==============================================================================

#if !defined(_WIN32)

class UnixSocketTransport : public SocketTransport {
public:
    UnixSocketTransport(const ChannelConfig& config);

    bool connect(const std::string& path) override;

    // Act as a server
    bool bind(const std::string& path);
    bool listen(int backlog = 128);
    std::unique_ptr<ITransport> accept();

    // Unix socket-specific
    bool setPassCred(bool enable);
};

#endif // !_WIN32

//==============================================================================
// UDP socket transport (connectionless, high performance)
//==============================================================================

class UdpSocketTransport : public ITransport {
public:
    UdpSocketTransport(const ChannelConfig& config);
    ~UdpSocketTransport() override;

    // Connect (set the default destination)
    bool connect(const std::string& address) override;
    bool disconnect() override;
    bool isConnected() const override;

    // Send/receive
    bool send(const void* data, size_t size) override;
    size_t receive(void* buffer, size_t size) override;

    // UDP-specific - send to an explicit address
    bool sendTo(const void* data, size_t size, const std::string& address, uint16_t port);
    ssize_t receiveFrom(void* buffer, size_t size, std::string& sourceAddr, uint16_t& sourcePort);

    void sendAsync(std::vector<uint8_t> data,
                   std::function<void(bool)> callback) override;
    void receiveAsync(std::function<void(std::vector<uint8_t>)> callback) override;

    ChannelState getState() const override { return state_; }
    std::string getLastError() const override { return lastError_; }
    int getFd() const override { return static_cast<int>(socket_); }

    size_t getAvailable() const override;
    size_t getWritable() const override;

    // Multicast support
    bool joinMulticastGroup(const std::string& group);
    bool leaveMulticastGroup(const std::string& group);
    bool setMulticastTTL(int ttl);
    bool setMulticastInterface(const std::string& iface);

    // Broadcast support
    bool setBroadcast(bool enable);

private:
    bool createSocket();
    void closeSocket();
    bool setSocketOptions();

    ChannelConfig config_;
    socket_t socket_{INVALID_SOCKET};
    std::atomic<ChannelState> state_{ChannelState::Disconnected};
    std::string lastError_;

    struct sockaddr_in multicastAddr_;
    bool isMulticast_{false};
};

//==============================================================================
// Named pipe transport (Windows local machine)
//==============================================================================

#ifdef _WIN32

class NamedPipeTransport : public ITransport {
public:
    NamedPipeTransport(const ChannelConfig& config);
    ~NamedPipeTransport() override;

    bool connect(const std::string& name) override;
    bool disconnect() override;
    bool isConnected() const override;

    bool send(const void* data, size_t size) override;
    size_t receive(void* buffer, size_t size) override;

    void sendAsync(std::vector<uint8_t> data,
                   std::function<void(bool)> callback) override;
    void receiveAsync(std::function<void(std::vector<uint8_t>)> callback) override;

    ChannelState getState() const override { return state_; }
    std::string getLastError() const override { return lastError_; }
    int getFd() const override { return -1; }  // not supported on Windows

    size_t getAvailable() const override;
    size_t getWritable() const override;

    // Act as a server
    bool createServer(const std::string& name, int maxInstances = PIPE_UNLIMITED_INSTANCES);
    bool waitForConnection();
    HANDLE disconnectEvent() { return disconnectEvent_; }

private:
    ChannelConfig config_;
    HANDLE handle_{INVALID_HANDLE_VALUE};
    HANDLE disconnectEvent_{nullptr};
    std::atomic<ChannelState> state_{ChannelState::Disconnected};
    std::string lastError_;
    std::wstring pipeName_;
};

#endif // _WIN32

//==============================================================================
// Transport factory
//==============================================================================

class TransportFactory {
public:
    static std::unique_ptr<ITransport> create(TransportType type,
                                               const ChannelConfig& config);

    // Auto-select the best transport
    static std::unique_ptr<ITransport> createAuto(const ChannelConfig& config);

    // Check whether a transport type is available
    static bool isAvailable(TransportType type);
};

//==============================================================================
// Convenience helpers
//==============================================================================

// Initialize the socket library (Windows needs WSAStartup)
class SocketInitializer {
public:
    SocketInitializer();
    ~SocketInitializer();

    bool isInitialized() const { return initialized_; }
    static SocketInitializer& instance();

private:
    bool initialized_{false};
    #ifdef _WIN32
    WSADATA wsaData_;
    #endif
};

} // namespace ipc
} // namespace apollo
