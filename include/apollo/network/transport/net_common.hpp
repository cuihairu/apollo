#pragma once

#ifdef _WIN32
    #ifdef ERROR
        #undef ERROR
    #endif
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #pragma comment(lib, "ws2_32.lib")
    using socket_t = SOCKET;
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <unistd.h>
    using socket_t = int;
    const int INVALID_SOCKET = -1;
    const int SOCKET_ERROR = -1;
    const int SD_SEND = SHUT_WR;
    const int SD_RECEIVE = SHUT_RD;
    const int SD_BOTH = SHUT_RDWR;
    #define closesocket close
#endif

#include <cstdint>
#include <string>
#include <memory>
#include <functional>

namespace apollo::net {

/// Network error codes
enum class NetError {
    SUCCESS = 0,
    INVALID_PARAM,
    SOCKET_CREATE_FAILED,
    SOCKET_BIND_FAILED,
    SOCKET_LISTEN_FAILED,
    SOCKET_ACCEPT_FAILED,
    SOCKET_CONNECT_FAILED,
    SOCKET_SEND_FAILED,
    SOCKET_RECV_FAILED,
    SOCKET_CLOSED,
    WOULDBLOCK,
    TIMEOUT,
    UNKNOWN
};

/// Network address
class NetAddress {
public:
    NetAddress() = default;
    NetAddress(const std::string& ip, uint16_t port);
    NetAddress(const sockaddr_in& addr);

    std::string GetIP() const;
    uint16_t GetPort() const;
    const sockaddr_in& GetSockAddr() const { return addr_; }
    sockaddr_in& GetSockAddr() { return addr_; }

    std::string ToString() const;

private:
    sockaddr_in addr_{};
};

/// Network event types
enum class NetEventType : uint8_t {
    NONE  = 0x00,
    READ  = 0x01,   // readable event
    WRITE = 0x02,   // writable event
    ERR   = 0x04,   // error event
    CLOSE = 0x08,   // close event

    // Backward-compatible aliases
    READABLE = READ,
    WRITABLE = WRITE
};

constexpr NetEventType operator|(NetEventType a, NetEventType b) {
    return static_cast<NetEventType>(
        static_cast<uint8_t>(a) | static_cast<uint8_t>(b)
    );
}

constexpr NetEventType operator&(NetEventType a, NetEventType b) {
    return static_cast<NetEventType>(
        static_cast<uint8_t>(a) & static_cast<uint8_t>(b)
    );
}

constexpr NetEventType& operator|=(NetEventType& a, NetEventType b) {
    a = a | b;
    return a;
}

constexpr bool HasEvent(NetEventType value, NetEventType flag) {
    return static_cast<uint8_t>(value & flag) != 0;
}

/// Network event handler interface
class INetEventHandler {
public:
    virtual ~INetEventHandler() = default;

    /// Connection established
    virtual void OnConnected([[maybe_unused]] socket_t sockfd,
                             [[maybe_unused]] const NetAddress& addr) {}

    /// Connection closed
    virtual void OnDisconnected([[maybe_unused]] socket_t sockfd) {}

    /// Data readable
    virtual void OnReadable([[maybe_unused]] socket_t sockfd) {}

    /// Data writable
    virtual void OnWritable([[maybe_unused]] socket_t sockfd) {}

    /// Error occurred
    virtual void OnError([[maybe_unused]] socket_t sockfd,
                         [[maybe_unused]] NetError error) {}
};

/// Network statistics
struct NetStats {
    uint64_t bytesSent = 0;
    uint64_t bytesReceived = 0;
    uint64_t packetsSent = 0;
    uint64_t packetsReceived = 0;
    uint64_t connectionsAccepted = 0;
    uint64_t connectionsActive = 0;
    uint64_t connectionsTotal = 0;
    uint64_t errors = 0;
};

}  // namespace apollo::net
