#pragma once

#include "apollo/ipc/channel.h"
#include <atomic>
#include <memory>
#include <functional>
#include <vector>
#include <unordered_map>

// Platform detection
#if defined(_WIN32)
    #define APOLLO_IO_IOCP
    #include <windows.h>
#elif defined(__linux__)
    #if defined(__has_include)
        #if __has_include(<linux/io_uring.h>)
            #define APOLLO_IO_URING
            #include <linux/io_uring.h>
        #else
            #define APOLLO_IO_EPOLL
            #include <sys/epoll.h>
        #endif
    #else
        #define APOLLO_IO_EPOLL
        #include <sys/epoll.h>
    #endif
#elif defined(__APPLE__) || defined(__FreeBSD__)
    #define APOLLO_IO_KQUEUE
    #include <sys/event.h>
#endif

namespace apollo {
namespace ipc {

//==============================================================================
// IO operation types
//==============================================================================

enum class IoOp : uint8_t {
    Accept,
    Connect,
    Read,
    Write,
    Close,
    Timeout
};

//==============================================================================
// IO events
//==============================================================================

struct IoEvent {
    void* userData;              // user data
    int64_t result;              // operation result (byte count or error code)
    uint32_t error;              // error code
    IoOp operation;              // operation type

    // implicit conversion to bool (checks success)
    explicit operator bool() const { return error == 0; }
    bool isError() const { return error != 0; }
};

//==============================================================================
// IO operation completion callbacks
//==============================================================================

using IoCallback = std::function<void(const IoEvent&)>;

//==============================================================================
// Async IO operation
//==============================================================================

struct AsyncOp {
    void* userData = nullptr;
    IoCallback callback;
    int fd = -1;
    std::vector<uint8_t> buffer;  // data to write
    size_t offset = 0;
    uint32_t flags = 0;
};

//==============================================================================
// IO multiplexing abstract interface
//==============================================================================

class IoMultiplexer {
public:
    virtual ~IoMultiplexer() = default;

    // start/stop
    virtual bool start() = 0;
    virtual void stop() = 0;
    virtual bool isRunning() const = 0;

    // register file descriptors
    virtual bool registerFd(int fd, uint32_t events) = 0;
    virtual bool unregisterFd(int fd) = 0;
    virtual bool modifyFd(int fd, uint32_t events) = 0;

    // async operations
    virtual bool postRead(int fd, void* buffer, size_t size,
                          AsyncOp::IoCallback callback, void* userData = nullptr) = 0;
    virtual bool postWrite(int fd, const void* data, size_t size,
                           AsyncOp::IoCallback callback, void* userData = nullptr) = 0;
    virtual bool postAccept(int listenFd,
                            AsyncOp::IoCallback callback, void* userData = nullptr) = 0;
    virtual bool postConnect(int fd, const std::string& address,
                             uint16_t port,
                             AsyncOp::IoCallback callback, void* userData = nullptr) = 0;

    // timers
    virtual uint64_t scheduleTimer(uint32_t delayMs,
                                   std::function<void()> callback) = 0;
    virtual bool cancelTimer(uint64_t timerId) = 0;

    // event loop
    virtual void runOnce(uint32_t timeoutMs = 0) = 0;
    virtual void run() = 0;

    // stats
    virtual size_t getPendingOps() const = 0;
    virtual size_t getProcessedOps() const = 0;

    // factory methods
    static std::unique_ptr<IoMultiplexer> create(size_t maxEvents = 1024);
    static const char* getBackendName();
};

//==============================================================================
// IOCP implementation (Windows)
//==============================================================================

#ifdef APOLLO_IO_IOCP

class IocpMultiplexer : public IoMultiplexer {
public:
    explicit IocpMultiplexer(size_t maxEvents = 1024);
    ~IocpMultiplexer() override;

    bool start() override;
    void stop() override;
    bool isRunning() const override { return running_; }

    bool registerFd(int fd, uint32_t events) override;
    bool unregisterFd(int fd) override;
    bool modifyFd(int fd, uint32_t events) override;

    bool postRead(int fd, void* buffer, size_t size,
                  AsyncOp::IoCallback callback, void* userData = nullptr) override;
    bool postWrite(int fd, const void* data, size_t size,
                   AsyncOp::IoCallback callback, void* userData = nullptr) override;
    bool postAccept(int listenFd,
                    AsyncOp::IoCallback callback, void* userData = nullptr) override;
    bool postConnect(int fd, const std::string& address, uint16_t port,
                     AsyncOp::IoCallback callback, void* userData = nullptr) override;

    uint64_t scheduleTimer(uint32_t delayMs, std::function<void()> callback) override;
    bool cancelTimer(uint64_t timerId) override;

    void runOnce(uint32_t timeoutMs = 0) override;
    void run() override;

    size_t getPendingOps() const override { return pendingOps_; }
    size_t getProcessedOps() const override { return processedOps_; }

    // IOCP specifics
    HANDLE getIocpHandle() const { return iocpHandle_; }

private:
    struct IocpOperation {
        OVERLAPPED overlapped{};
        AsyncOp asyncOp;
        std::vector<uint8_t> buffer;
        int fd;
        bool accept;
        SOCKET acceptSocket;
        char acceptAddrBuf[sizeof(SOCKADDR_IN) + 16];
    };

    bool processCompletion(DWORD bytesTransferred, ULONG_PTR completionKey, LPOVERLAPPED overlapped);
    IocpOperation* createOp(int fd, const AsyncOp& asyncOp);

    HANDLE iocpHandle_{nullptr};
    HANDLE wakeupEvent_{nullptr};
    std::atomic<bool> running_{false};
    size_t maxEvents_;

    std::atomic<size_t> pendingOps_{0};
    std::atomic<size_t> processedOps_{0};

    // timer thread
    std::thread timerThread_;
    std::mutex timerMutex_;
    std::unordered_map<uint64_t, std::function<void()>> timers_;
    std::atomic<uint64_t> nextTimerId_{1};
};

#endif // APOLLO_IO_IOCP

//==============================================================================
// io_uring implementation (Linux 5.1+)
//==============================================================================

#ifdef APOLLO_IO_URING

class IoUringMultiplexer : public IoMultiplexer {
public:
    explicit IoUringMultiplexer(size_t queueDepth = 1024, size_t entries = 256);
    ~IoUringMultiplexer() override;

    bool start() override;
    void stop() override;
    bool isRunning() const override { return running_; }

    bool registerFd(int fd, uint32_t events) override;
    bool unregisterFd(int fd) override;
    bool modifyFd(int fd, uint32_t events) override;

    bool postRead(int fd, void* buffer, size_t size,
                  AsyncOp::IoCallback callback, void* userData = nullptr) override;
    bool postWrite(int fd, const void* data, size_t size,
                   AsyncOp::IoCallback callback, void* userData = nullptr) override;
    bool postAccept(int listenFd,
                    AsyncOp::IoCallback callback, void* userData = nullptr) override;
    bool postConnect(int fd, const std::string& address, uint16_t port,
                     AsyncOp::IoCallback callback, void* userData = nullptr) override;

    uint64_t scheduleTimer(uint32_t delayMs, std::function<void()> callback) override;
    bool cancelTimer(uint64_t timerId) override;

    void runOnce(uint32_t timeoutMs = 0) override;
    void run() override;

    size_t getPendingOps() const override { return pendingOps_; }
    size_t getProcessedOps() const override { return processedOps_; }

    // io_uring specifics
    struct io_uring* getRing() const { return ring_.get(); }

private:
    struct RingDeleter {
        void operator()(struct io_uring* ring) const;
    };

    std::unique_ptr<struct io_uring, RingDeleter> ring_;
    std::atomic<bool> running_{false};
    size_t queueDepth_;

    std::atomic<size_t> pendingOps_{0};
    std::atomic<size_t> processedOps_{0};

    // timer support (io_uring native)
    std::mutex timerMutex_;
    std::unordered_map<uint64_t, std::function<void()>> timers_;
    std::atomic<uint64_t> nextTimerId_{1};
};

#endif // APOLLO_IO_URING

//==============================================================================
// epoll implementation (Linux fallback)
//==============================================================================

#ifdef APOLLO_IO_EPOLL

class EpollMultiplexer : public IoMultiplexer {
public:
    explicit EpollMultiplexer(size_t maxEvents = 1024);
    ~EpollMultiplexer() override;

    bool start() override;
    void stop() override;
    bool isRunning() const override { return running_; }

    bool registerFd(int fd, uint32_t events) override;
    bool unregisterFd(int fd) override;
    bool modifyFd(int fd, uint32_t events) override;

    bool postRead(int fd, void* buffer, size_t size,
                  AsyncOp::IoCallback callback, void* userData = nullptr) override;
    bool postWrite(int fd, const void* data, size_t size,
                   AsyncOp::IoCallback callback, void* userData = nullptr) override;
    bool postAccept(int listenFd,
                    AsyncOp::IoCallback callback, void* userData = nullptr) override;
    bool postConnect(int fd, const std::string& address, uint16_t port,
                     AsyncOp::IoCallback callback, void* userData = nullptr) override;

    uint64_t scheduleTimer(uint32_t delayMs, std::function<void()> callback) override;
    bool cancelTimer(uint64_t timerId) override;

    void runOnce(uint32_t timeoutMs = 0) override;
    void run() override;

    size_t getPendingOps() const override { return pendingOps_; }
    size_t getProcessedOps() const override { return processedOps_; }

    // epoll specifics
    int getEpollFd() const { return epollFd_; }

private:
    struct FdContext {
        int fd;
        uint32_t events;
        std::function<void(int, uint32_t)> callback;
        std::vector<uint8_t> readBuffer;
        std::queue<std::vector<uint8_t>> writeQueue;
    };

    bool processEvents(int count);
    void handleRead(FdContext* ctx);
    void handleWrite(FdContext* ctx);
    void handleAccept(FdContext* ctx);

    int epollFd_{-1};
    int wakeupFd_{-1};          // eventfd used for wakeup
    std::vector<struct epoll_event> events_;
    std::atomic<bool> running_{false};
    size_t maxEvents_;

    std::atomic<size_t> pendingOps_{0};
    std::atomic<size_t> processedOps_{0};

    std::unordered_map<int, FdContext> fdContexts_;
    std::mutex fdMutex_;

    // timer support
    std::thread timerThread_;
    std::mutex timerMutex_;
    std::unordered_map<uint64_t, std::function<void()>> timers_;
    std::atomic<uint64_t> nextTimerId_{1};
    std::atomic<bool> timerRunning_{false};
};

#endif // APOLLO_IO_EPOLL

//==============================================================================
// kqueue implementation (macOS/BSD)
//==============================================================================

#ifdef APOLLO_IO_KQUEUE

class KqueueMultiplexer : public IoMultiplexer {
public:
    explicit KqueueMultiplexer(size_t maxEvents = 1024);
    ~KqueueMultiplexer() override;

    bool start() override;
    void stop() override;
    bool isRunning() const override { return running_; }

    bool registerFd(int fd, uint32_t events) override;
    bool unregisterFd(int fd) override;
    bool modifyFd(int fd, uint32_t events) override;

    bool postRead(int fd, void* buffer, size_t size,
                  AsyncOp::IoCallback callback, void* userData = nullptr) override;
    bool postWrite(int fd, const void* data, size_t size,
                   AsyncOp::IoCallback callback, void* userData = nullptr) override;
    bool postAccept(int listenFd,
                    AsyncOp::IoCallback callback, void* userData = nullptr) override;
    bool postConnect(int fd, const std::string& address, uint16_t port,
                     AsyncOp::IoCallback callback, void* userData = nullptr) override;

    uint64_t scheduleTimer(uint32_t delayMs, std::function<void()> callback) override;
    bool cancelTimer(uint64_t timerId) override;

    void runOnce(uint32_t timeoutMs = 0) override;
    void run() override;

    size_t getPendingOps() const override { return pendingOps_; }
    size_t getProcessedOps() const override { return processedOps_; }

    // kqueue specifics
    int getKqueueFd() const { return kqFd_; }

private:
    struct FdContext {
        int fd;
        uint16_t filter;      // EVFILT_READ or EVFILT_WRITE
        std::function<void(int, uint16_t)> callback;
        std::vector<uint8_t> readBuffer;
        std::queue<std::vector<uint8_t>> writeQueue;
    };

    int kqFd_{-1};
    std::vector<struct kevent> events_;
    std::atomic<bool> running_{false};
    size_t maxEvents_;

    std::atomic<size_t> pendingOps_{0};
    std::atomic<size_t> processedOps_{0};

    std::unordered_map<int, FdContext> fdContexts_;
    std::mutex fdMutex_;
};

#endif // APOLLO_IO_KQUEUE

//==============================================================================
// Async Channel on top of an IoMultiplexer
//==============================================================================

class AsyncChannel : public Channel {
public:
    AsyncChannel(std::unique_ptr<IoMultiplexer> multiplexer,
                 const ChannelConfig& config);
    ~AsyncChannel() override;

    // connection management
    bool connect() override;
    void disconnect() override;
    bool isConnected() const override;
    ChannelState getState() const override { return state_; }

    bool bind() override;
    bool listen() override;
    std::unique_ptr<Channel> accept() override;

    // send messages
    SendResult send(const Message& msg) override;
    SendResult send(const BinaryMessage& msg) override;
    SendResult send(const TextMessage& msg) override;
    SendResult sendRaw(const void* data, size_t size) override;

    void sendAsync(const Message& msg,
                   std::function<void(SendResult)> callback) override;
    SendResult trySend(const Message& msg) override;

    // receive messages
    Message receive() override;
    bool receive(Message& msg) override;
    bool tryReceive(Message& msg) override;
    void receiveAsync(std::function<void(Message)> callback) override;
    bool receive(Message& msg, uint32_t timeoutMs) override;

    // subscription mode
    void subscribe(uint32_t msgType, MessageCallback callback) override;
    void unsubscribe(uint32_t msgType) override;
    void subscribeAll(MessageCallback callback) override;
    void unsubscribeAll() override;

    void startMessageLoop() override;
    void stopMessageLoop() override;
    bool isMessageLoopRunning() const override;

    // request-reply
    std::future<Message> request(const Message& req, uint32_t timeoutMs) override;
    void setRequestHandler(std::function<Message(const Message&)> handler) override;

    // backpressure control
    void setBackpressureStrategy(BackpressureStrategy strategy) override;
    BackpressureStrategy getBackpressureStrategy() const override;
    bool isHighWatermark() const override;
    bool isLowWatermark() const override;
    size_t getPendingMessages() const override;
    size_t getPendingBytes() const override;
    void onHighWatermark(WatermarkCallback callback) override;
    void onLowWatermark(WatermarkCallback callback) override;

    // auto-reconnect
    void enableAutoReconnect(bool enable) override;
    bool isAutoReconnectEnabled() const override;
    bool reconnect() override;
    int getReconnectCount() const override;
    int getRemainingRetries() const override;
    uint32_t getNextReconnectDelay() const override;
    void setReconnectConfig(const ReconnectConfig& config) override;
    ReconnectConfig getReconnectConfig() const override;

    // properties
    std::string getName() const override { return config_.name; }
    TransportType getTransportType() const override { return config_.transport; }
    ChannelMode getMode() const override { return config_.mode; }
    ChannelConfig getConfig() const override { return config_; }

    // stats
    size_t getSentBytes() const override { return sentBytes_; }
    size_t getReceivedBytes() const override { return receivedBytes_; }
    size_t getSentMessages() const override { return sentMessages_; }
    size_t getReceivedMessages() const override { return receivedMessages_; }
    size_t getDroppedMessages() const override { return droppedMessages_; }

    // event callbacks
    void onStateChange(StateCallback callback) override;
    void onError(ErrorCallback callback) override;
    void onClose(CloseCallback callback) override;

    // access the underlying multiplexer
    IoMultiplexer* getMultiplexer() const { return multiplexer_.get(); }
    int getFd() const { return fd_; }

private:
    // connection management
    bool doConnect();
    bool doBind();
    void doAccept(std::unique_ptr<AsyncChannel> peer, SOCKET sock);
    void onConnected();
    void onDisconnected();
    void onError(const std::string& error);

    // send/receive handling
    void handleRead(const IoEvent& event);
    void handleWrite(const IoEvent& event);
    void processMessage(const void* data, size_t size);

    // reconnect logic
    void startReconnectThread();
    void stopReconnectThread();
    void reconnectThreadFunc();
    uint32_t calculateReconnectDelay() const;

    // heartbeat and health check
    void startHeartbeat();
    void stopHeartbeat();
    void sendHeartbeat();
    void checkHealth();

    std::unique_ptr<IoMultiplexer> multiplexer_;
    ChannelConfig config_;

    int fd_{-1};
    std::atomic<ChannelState> state_{ChannelState::Disconnected};

    // stats
    std::atomic<size_t> sentBytes_{0};
    std::atomic<size_t> receivedBytes_{0};
    std::atomic<size_t> sentMessages_{0};
    std::atomic<size_t> receivedMessages_{0};
    std::atomic<size_t> droppedMessages_{0};

    // receive buffer
    std::vector<uint8_t> recvBuffer_;
    size_t recvOffset_{0};
    size_t recvNeeded_{0};

    // subscriptions
    std::unordered_map<uint32_t, MessageCallback> subscriptions_;
    std::mutex subscriptionMutex_;

    // callbacks
    StateCallback stateCallback_;
    ErrorCallback errorCallback_;
    CloseCallback closeCallback_;

    // reconnect
    std::thread reconnectThread_;
    std::atomic<bool> reconnectRunning_{false};
    std::atomic<int> reconnectCount_{0};
    ReconnectConfig reconnectConfig_;

    // heartbeat
    std::thread heartbeatThread_;
    std::atomic<bool> heartbeatRunning_{false};
    std::atomic<uint64_t> lastReceiveTime_{0};

    // backpressure
    std::unique_ptr<BackpressureManager> backpressure_;
    WatermarkCallback highWatermarkCallback_;
    WatermarkCallback lowWatermarkCallback_;

    // request-response
    std::unordered_map<uint64_t, std::promise<Message>> pendingRequests_;
    std::mutex requestMutex_;
    std::atomic<uint64_t> nextRequestId_{1};

    // message loop
    std::thread messageLoopThread_;
    std::atomic<bool> messageLoopRunning_{false};
};

} // namespace ipc
} // namespace apollo
