/**
 * @file http.cpp
 * @brief HTTP server and client implementation
 */

#include "apollo/net/http.h"
#include <algorithm>
#include <thread>
#include <queue>
#include <mutex>
#include <atomic>
#include <chrono>
#include <exception>
#include <functional>
#include <sstream>
#include <cstring>

#ifdef _WIN32
    #pragma comment(lib, "ws2_32.lib")
    #include <winsock2.h>
    #include <ws2tcpip.h>
    typedef SOCKET socket_t;
    #define INVALID_SOCKET_VALUE INVALID_SOCKET
    #define SOCKET_ERROR_VALUE SOCKET_ERROR
    #define closesocket closesocket
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <fcntl.h>
    #include <unistd.h>
    #include <errno.h>
    #include <string.h>
    typedef int socket_t;
    #define INVALID_SOCKET_VALUE -1
    #define SOCKET_ERROR_VALUE -1
    #define closesocket close
#endif

namespace apollo {
namespace net {
namespace http {

//==============================================================================
// Network initialization
//==============================================================================

namespace detail {
    struct NetworkInitializer {
        NetworkInitializer() {
#ifdef _WIN32
            WSADATA wsaData;
            WSAStartup(MAKEWORD(2, 2), &wsaData);
#endif
        }
        ~NetworkInitializer() {
#ifdef _WIN32
            WSACleanup();
#endif
        }
    };

    static NetworkInitializer g_networkInit;
}

//==============================================================================
// Simple socket connection (for HTTP)
//==============================================================================

class SimpleSocket {
public:
    SimpleSocket() : socket_(INVALID_SOCKET_VALUE) {}
    explicit SimpleSocket(socket_t sock) : socket_(sock) {}

    ~SimpleSocket() {
        close();
    }

    // Copying is disabled
    SimpleSocket(const SimpleSocket&) = delete;
    SimpleSocket& operator=(const SimpleSocket&) = delete;

    // Moving is allowed
    SimpleSocket(SimpleSocket&& other) noexcept : socket_(other.socket_) {
        other.socket_ = INVALID_SOCKET_VALUE;
    }

    SimpleSocket& operator=(SimpleSocket&& other) noexcept {
        if (this != &other) {
            close();
            socket_ = other.socket_;
            other.socket_ = INVALID_SOCKET_VALUE;
        }
        return *this;
    }

    bool isValid() const { return socket_ != INVALID_SOCKET_VALUE; }

    int send(const char* data, size_t size) {
        if (!isValid()) return -1;
#ifdef _WIN32
        return ::send(socket_, data, static_cast<int>(size), 0);
#else
#ifdef MSG_NOSIGNAL
        // Linux: send after the peer closed does not raise SIGPIPE (which kills the
        // process by default), it returns EPIPE
        return ::send(socket_, data, size, MSG_NOSIGNAL);
#else
#if defined(SO_NOSIGPIPE)
        // macOS/BSD lack MSG_NOSIGNAL: set SO_NOSIGPIPE on the socket so send returns
        // EPIPE instead (one-time setup)
        if (!nosigpipeSet_) {
            int on = 1;
            ::setsockopt(socket_, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
            nosigpipeSet_ = true;
        }
#endif
        return ::send(socket_, data, size, 0);
#endif
#endif
    }

    int receive(char* buffer, size_t size) {
        if (!isValid()) return -1;
#ifdef _WIN32
        return ::recv(socket_, buffer, static_cast<int>(size), 0);
#else
        return ::recv(socket_, buffer, size, 0);
#endif
    }

    void close() {
        if (isValid()) {
            ::closesocket(socket_);
            socket_ = INVALID_SOCKET_VALUE;
        }
    }

    socket_t get() const { return socket_; }

    void setSocket(socket_t sock) { socket_ = sock; }

protected:
    socket_t socket_;
#if !defined(_WIN32) && !defined(MSG_NOSIGNAL) && defined(SO_NOSIGPIPE)
    bool nosigpipeSet_ = false;
#endif
};

//==============================================================================
// HTTP connection interface (simple implementation)
//==============================================================================

class IConnection {
public:
    virtual ~IConnection() = default;
    virtual int send(const char* data, size_t size) = 0;
    virtual int receive(char* buffer, size_t size) = 0;
    virtual void close() = 0;
    virtual bool isConnected() const = 0;
    // Underlying socket descriptor (used by the connection thread's select for
    // readability / line-pull)
    virtual socket_t fd() const = 0;
};

//==============================================================================
// Socket connection implementation
//==============================================================================

class SocketConnection : public IConnection {
public:
    explicit SocketConnection(socket_t sock) : socket_(sock) {}
    ~SocketConnection() override { socket_.close(); }

    int send(const char* data, size_t size) override {
        return socket_.send(data, size);
    }

    int receive(char* buffer, size_t size) override {
        return socket_.receive(buffer, size);
    }

    void close() override {
        socket_.close();
    }

    bool isConnected() const override {
        return socket_.isValid();
    }

    socket_t fd() const override {
        return socket_.get();
    }

private:
    SimpleSocket socket_;
};

//==============================================================================
// HTTP listener
//==============================================================================

class Listener {
public:
    static std::unique_ptr<Listener> create() {
        return std::unique_ptr<Listener>(new Listener());
    }

    ~Listener() {
        close();
    }

    bool bind(const std::string& address, uint16_t port) {
        socket_.setSocket(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
        if (!socket_.isValid()) {
            return false;
        }

        // Set SO_REUSEADDR
        int opt = 1;
        ::setsockopt(socket_.get(), SOL_SOCKET, SO_REUSEADDR,
            reinterpret_cast<const char*>(&opt), sizeof(opt));

        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(port);

        if (!address.empty() && address != "0.0.0.0" && address != "*") {
#ifdef _WIN32
            addr.sin_addr.s_addr = ::inet_addr(address.c_str());
#else
            ::inet_pton(AF_INET, address.c_str(), &addr.sin_addr);
#endif
        }

        return ::bind(socket_.get(), reinterpret_cast<struct sockaddr*>(&addr),
                      sizeof(addr)) == 0;
    }

    bool listen(int backlog = 128) {
        if (::listen(socket_.get(), backlog) != 0) {
            return false;
        }
        // Non-blocking listening socket: with no connection, acceptLoop checks
        // running_ every 10ms; stop() sets running_=false and it exits (a
        // blocking accept would not unblock on the flag / close)
#ifdef _WIN32
        u_long nonBlocking = 1;
        ioctlsocket(socket_.get(), FIONBIO, &nonBlocking);
#else
        int flags = fcntl(socket_.get(), F_GETFL, 0);
        if (flags >= 0) {
            fcntl(socket_.get(), F_SETFL, flags | O_NONBLOCK);
        }
#endif
        return true;
    }

    std::shared_ptr<IConnection> accept() {
        struct sockaddr_in clientAddr{};
        socklen_t addrLen = sizeof(clientAddr);

        socket_t clientSock = ::accept(socket_.get(),
            reinterpret_cast<struct sockaddr*>(&clientAddr), &addrLen);

        if (clientSock == INVALID_SOCKET_VALUE) {
            return nullptr;
        }

        // macOS/BSD accept() inherits O_NONBLOCK from the listening socket (Linux
        // does not): clear it back to blocking so the connection thread's select/recv
        // wait with the original semantics
#ifdef _WIN32
        u_long blocking = 0;
        ioctlsocket(clientSock, FIONBIO, &blocking);
#else
        int clientFlags = fcntl(clientSock, F_GETFL, 0);
        if (clientFlags >= 0) {
            fcntl(clientSock, F_SETFL, clientFlags & ~O_NONBLOCK);
        }
#endif

        return std::make_shared<SocketConnection>(clientSock);
    }

    void close() {
        socket_.close();
    }

private:
    Listener() = default;

    SimpleSocket socket_;
};

//==============================================================================
// HTTP connector
//==============================================================================

class Connector {
public:
    static std::unique_ptr<Connector> create() {
        return std::unique_ptr<Connector>(new Connector());
    }

    ~Connector() {
        close();
    }

    bool connect(const std::string& host, uint16_t port, uint32_t timeoutMs) {
        // Create the socket
        socket_.setSocket(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
        if (!socket_.isValid()) {
            return false;
        }

        // Switch to non-blocking mode for the timeout
#ifdef _WIN32
        u_long mode = 1;
        ioctlsocket(socket_.get(), FIONBIO, &mode);
#else
        int flags = fcntl(socket_.get(), F_GETFL, 0);
        fcntl(socket_.get(), F_SETFL, flags | O_NONBLOCK);
#endif

        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);

        // Resolve the host name
        if (!resolveHost(host, addr)) {
            close();
            return false;
        }

        // Attempt the connection
        int result = ::connect(socket_.get(),
            reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));

#ifdef _WIN32
        if (result == SOCKET_ERROR_VALUE) {
            int err = WSAGetLastError();
            if (err == WSAEWOULDBLOCK) {
                // Wait for the connection to complete
                if (waitForWrite(timeoutMs)) {
                    // Check whether the connection succeeded
                    int opt = 0;
                    socklen_t optLen = sizeof(opt);
                    getsockopt(socket_.get(), SOL_SOCKET, SO_ERROR,
                        reinterpret_cast<char*>(&opt), &optLen);
                    if (opt == 0) {
                        // Restore blocking mode
                        u_long mode = 0;
                        ioctlsocket(socket_.get(), FIONBIO, &mode);
                        return true;
                    }
                }
            }
        }
#else
        if (result == SOCKET_ERROR_VALUE && errno == EINPROGRESS) {
            if (waitForWrite(timeoutMs)) {
                int opt = 0;
                socklen_t optLen = sizeof(opt);
                getsockopt(socket_.get(), SOL_SOCKET, SO_ERROR, &opt, &optLen);
                if (opt == 0) {
                    // Restore blocking mode
                    int flags = fcntl(socket_.get(), F_GETFL, 0);
                    fcntl(socket_.get(), F_SETFL, flags & ~O_NONBLOCK);
                    return true;
                }
            }
        }
#endif

        close();
        return false;
    }

    int send(const char* data, size_t size) {
        return socket_.send(data, size);
    }

    int receive(char* buffer, size_t size) {
        return socket_.receive(buffer, size);
    }

    void close() {
        socket_.close();
    }

    // Wait for the peer to be readable (with timeout). Returns: >0 readable,
    // 0 timeout/no event, <0 error
    int waitReadable(int timeoutMs) {
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(socket_.get(), &readSet);

        struct timeval tv{};
        tv.tv_sec = timeoutMs / 1000;
        tv.tv_usec = (timeoutMs % 1000) * 1000;

        return select(static_cast<int>(socket_.get()) + 1, &readSet, nullptr, nullptr, &tv);
    }

private:
    Connector() = default;

    bool resolveHost(const std::string& host, struct sockaddr_in& addr) {
        // Try a direct IP address conversion first
#ifdef _WIN32
        addr.sin_addr.s_addr = ::inet_addr(host.c_str());
        if (addr.sin_addr.s_addr != INADDR_NONE) {
            return true;
        }
#else
        if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) == 1) {
            return true;
        }
#endif

        // TODO: implement DNS lookup
        // Simplified version: IP addresses only
        return false;
    }

    bool waitForWrite(uint32_t timeoutMs) {
        fd_set writeSet;
        FD_ZERO(&writeSet);
        FD_SET(socket_.get(), &writeSet);

        struct timeval tv{};
        tv.tv_sec = timeoutMs / 1000;
        tv.tv_usec = (timeoutMs % 1000) * 1000;

        return select(static_cast<int>(socket_.get()) + 1, nullptr, &writeSet, nullptr, &tv) > 0;
    }

    SimpleSocket socket_;
};

//==============================================================================
// HTTP connection
//==============================================================================

class HttpConnection : public std::enable_shared_from_this<HttpConnection> {
public:
    using Ptr = std::shared_ptr<HttpConnection>;

    static Ptr create(std::shared_ptr<IConnection> conn) {
        return std::shared_ptr<HttpConnection>(new HttpConnection(std::move(conn)));
    }

    void setHandler(RequestHandler handler) {
        handler_ = std::move(handler);
    }

    void onDataReceived(const char* data, size_t size) {
        receiveBuffer_.append(data, size);

        // Connection-side buffer cap (audit C2): a Content-Length-less streaming
        // feed or a header flood could otherwise push receiveBuffer_ to OOM —
        // when incomplete and over the cap, answer 413 and disconnect.
        constexpr size_t kMaxReceiveBuffer =
            RequestParser::kMaxBodySize + 64 * 1024;  // body cap + header allowance

        while (true) {
            size_t bytesConsumed = 0;
            Request request;
            bool bodyTooLarge = false;

            if (!RequestParser::parse(receiveBuffer_, request, bytesConsumed,
                                      &bodyTooLarge)) {
                if (bodyTooLarge || receiveBuffer_.size() > kMaxReceiveBuffer) {
                    respondAndClose(Response(StatusCode::PayloadTooLarge,
                                             "Payload Too Large"));
                    return;
                }
                break; // incomplete, wait for more data
            }

            receiveBuffer_ = receiveBuffer_.substr(bytesConsumed);

            // Handle the request
            Response response = handleRequest(request);

            // Send the response
            std::string responseStr = response.toString();
            if (conn_) {
                conn_->send(responseStr.data(), responseStr.size());
            }

            // Close the connection if keep-alive is not requested
            if (!request.shouldKeepAlive()) {
                close();
            }
        }
    }

    // Receiving thread: select for readability (period ≤timeoutMs, checking the
    // shutdown flag in between). Returns: 1 readable / 0 timeout / -1 shutdown or
    // error. On line-pull stop() sets shutdown and the thread exits on the next
    // select cycle (the original blocking recv could not be pulled).
    int waitReadable(const std::atomic<bool>& shutdown, int timeoutMs) {
        if (!conn_) return -1;
        fd_set readSet;
        FD_ZERO(&readSet);
        socket_t fd = conn_->fd();
        FD_SET(fd, &readSet);
        struct timeval tv{};
        tv.tv_sec = timeoutMs / 1000;
        tv.tv_usec = (timeoutMs % 1000) * 1000;
        int r = select(static_cast<int>(fd) + 1, &readSet, nullptr, nullptr, &tv);
        if (r > 0) return 1;
        if (r == 0) return shutdown.load() ? -1 : 0;
        return -1;
    }

    int receive(char* buffer, size_t size) {
        if (!conn_) return -1;
        return conn_->receive(buffer, size);
    }

    bool isConnected() const {
        return conn_ && conn_->isConnected();
    }

    void close() {
        if (conn_) {
            conn_->close();
        }
    }

private:
    HttpConnection(std::shared_ptr<IConnection> conn) : conn_(std::move(conn)) {}

    Response handleRequest(const Request& request) {
        if (handler_) {
            // A user route exception must not escape the connection thread (escaping
            // means std::terminate kills the host process, audit M2): render a 500 in
            // place and let the connection continue through the keep-alive reclaim path.
            try {
                return handler_(request);
            } catch (const std::exception&) {
                return Response::serverError();
            } catch (...) {
                return Response::serverError();
            }
        }
        return Response::ok("OK");
    }

    // Out-of-band response + disconnect (the 413 rejection surface: the original
    // uncapped protocol confusion / OOM surface, audit C2)
    void respondAndClose(Response response) {
        response.headers.setContentLength(response.body.size());
        const auto payload = response.toString();
        if (conn_) {
            conn_->send(payload.data(), payload.size());
        }
        close();
    }

    std::shared_ptr<IConnection> conn_;
    RequestHandler handler_;
    std::string receiveBuffer_;
};

//==============================================================================
// HTTP server
//==============================================================================

// Connection registry: connections_ + the connection-thread table + shutdown flag,
// held via shared_ptr; connection threads access only through this shared state,
// so nothing dangles after the server is destroyed (audit P1#7)
class ConnectionRegistry {
public:
    using HttpConnPtr = HttpConnection::Ptr;

    void add(HttpConnPtr conn) {
        std::lock_guard<std::mutex> lock(mutex_);
        connections_.push_back(conn);
    }

    // Removed in a unified way when the connection thread exits (the original
    // removeConnection was never called, leaking one entry per connection —
    // audit P1#7)
    void remove(HttpConnPtr conn) {
        std::lock_guard<std::mutex> lock(mutex_);
        connections_.erase(
            std::remove(connections_.begin(), connections_.end(), conn),
            connections_.end());
    }

    // Start connection threads and track them (joinable, joined by stop() during
    // line-pull). Each thread carries a done flag; acceptLoop periodically reaps
    // finished threads to keep the vector from growing without bound.
    void spawn(std::function<void()> fn) {
        auto done = std::make_shared<std::atomic<bool>>(false);
        std::thread t([fn, done]() {
            fn();
            done->store(true);
        });
        std::lock_guard<std::mutex> lock(mutex_);
        threads_.push_back(TrackedThread(std::move(t), std::move(done)));
    }

    void reapFinished() {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = threads_.begin(); it != threads_.end();) {
            if (it->done->load()) {
                if (it->thread.joinable()) {
                    it->thread.join();
                }
                it = threads_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void shutdown() {
        shuttingDown_.store(true);
    }

    const std::atomic<bool>& shuttingDown() const {
        return shuttingDown_;
    }

    // Line-pull: set shutdown then join all connection threads (each exits within
    // one ≤100ms select cycle)
    void joinAll() {
        std::vector<std::thread> toJoin;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& t : threads_) {
                if (t.thread.joinable()) {
                    toJoin.push_back(std::move(t.thread));
                }
            }
            threads_.clear();
        }
        for (auto& t : toJoin) {
            if (t.joinable()) {
                t.join();
            }
        }
    }

    size_t count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return connections_.size();
    }

private:
    struct TrackedThread {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
        TrackedThread(std::thread t, std::shared_ptr<std::atomic<bool>> d)
            : thread(std::move(t)), done(std::move(d)) {}
    };

    mutable std::mutex mutex_;
    std::vector<HttpConnPtr> connections_;
    std::vector<TrackedThread> threads_;
    std::atomic<bool> shuttingDown_{false};
};

// Built-in HTTP server (interface defined in http.h)
class BuiltinHttpServer : public HttpServer {
public:
    BuiltinHttpServer() : running_(false) {}

    ~BuiltinHttpServer() override {
        stop();
    }

    void setRouter(std::shared_ptr<Router> router) override {
        router_ = std::move(router);
    }

    Router* router() const override {
        return router_.get();
    }

    bool start(const std::string& address, uint16_t port) override {
        if (running_) {
            return false;
        }

        listener_ = Listener::create();
        if (!listener_ || !listener_->bind(address, port)) {
            return false;
        }

        if (!listener_->listen(128)) {
            return false;
        }

        registry_ = std::make_shared<ConnectionRegistry>();
        running_ = true;
        acceptThread_ = std::thread(&BuiltinHttpServer::acceptLoop, this);

        return true;
    }

    void stop() override {
        if (!running_.exchange(false)) {
            return;
        }

        if (listener_) {
            listener_->close();
        }
        if (acceptThread_.joinable()) {
            acceptThread_.join();
        }
        if (registry_) {
            // Line-pull: set shutdown → connection threads exit on their select
            // cycle → join
            registry_->shutdown();
            registry_->joinAll();
        }
    }

    bool isRunning() const override {
        return running_;
    }

    size_t getConnectionCount() const override {
        return registry_ ? registry_->count() : 0;
    }

private:
    void acceptLoop() {
        while (running_) {
            auto conn = listener_->accept();
            if (!conn) {
                if (running_) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                continue;
            }
            if (!running_) {
                conn->close();
                break;
            }

            registry_->reapFinished();

            // Capture shared_ptrs of router/registry: the connection thread accesses
            // only shared state, so nothing dangles after the server is destroyed
            // (the original handler captured a bare this — audit P1#7)
            auto router = router_;
            auto registry = registry_;
            auto httpConn = HttpConnection::create(conn);
            httpConn->setHandler([router](const Request& req) {
                if (router) {
                    return router->route(req);
                }
                return Response::ok();
            });

            registry->add(httpConn);

            registry->spawn([httpConn, conn, registry]() {
                char buffer[4096];
                while (conn && conn->isConnected()) {
                    // select cycle waiting for readability (checking shutdown in
                    // between), replacing the blocking recv: this thread is the only
                    // one sending/receiving on the connection, so after stop() sets
                    // shutdown it exits within the cycle
                    int wr = httpConn->waitReadable(registry->shuttingDown(), 100);
                    if (wr <= 0) break;
                    int bytesRead = conn->receive(buffer, sizeof(buffer));
                    if (bytesRead <= 0) break;
                    httpConn->onDataReceived(buffer, bytesRead);
                }
                conn->close();
                registry->remove(httpConn);  // unified removal (previously never called, leaked)
            });
        }
    }

    std::unique_ptr<Listener> listener_;
    std::thread acceptThread_;
    std::atomic<bool> running_;

    std::shared_ptr<ConnectionRegistry> registry_;
    std::shared_ptr<Router> router_;
};

std::unique_ptr<HttpServer> createHttpServer() {
    return std::make_unique<BuiltinHttpServer>();
}

//==============================================================================
// HTTP client
//==============================================================================

class BuiltinHttpClient : public HttpClient {
public:
    BuiltinHttpClient() = default;

    ~BuiltinHttpClient() override {
        disconnect();
    }

    bool connect(const std::string& host, uint16_t port, uint32_t timeoutMs = 5000) override {
        connector_ = Connector::create();
        if (!connector_) {
            return false;
        }

        if (!connector_->connect(host, port, timeoutMs)) {
            return false;
        }

        host_ = host;
        port_ = port;
        connected_ = true;
        return true;
    }

    void disconnect() override {
        if (connector_) {
            connector_->close();
            connector_.reset();
        }
        connected_ = false;
    }

    Response get(const std::string& uri, const Headers& headers = {}) override {
        return request(Method::Get, uri, headers, "");
    }

    Response post(const std::string& uri, const std::string& body,
                  const std::string& contentType = "text/plain") override {
        Headers headers;
        headers.setContentType(contentType);
        headers.setContentLength(body.size());
        return request(Method::Post, uri, headers, body);
    }

    Response request(Method method, const std::string& uri,
                     const Headers& headers = {}, const std::string& body = "") override {
        if (!connected_ && !reconnect()) {
            return Response::serverError("Not connected");
        }

        // Build the request
        std::ostringstream oss;
        oss << toString(method) << " " << uri << " HTTP/1.1\r\n";

        // Headers
        if (!headers.headers.empty()) {
            for (const auto& [key, value] : headers.headers) {
                oss << key << ": " << value << "\r\n";
            }
        }

        // Host header
        if (!headers.has("Host")) {
            oss << "Host: " << host_ << "\r\n";
        }

        // Connection header
        oss << "Connection: keep-alive\r\n";

        // Blank line
        oss << "\r\n";

        // Message body
        oss << body;

        std::string requestStr = oss.str();

        // Send
        if (connector_->send(requestStr.data(), requestStr.size()) < 0) {
            return Response::serverError("Send failed");
        }

        // Receive the response
        return receiveResponse();
    }

    void setResponseTimeout(uint32_t timeoutMs) override {
        responseTimeoutMs_ = timeoutMs;
    }

    void setMaxResponseSize(size_t maxSize) override {
        maxResponseSize_ = maxSize;
    }

private:
    bool reconnect() {
        if (!host_.empty() && port_ > 0) {
            return connect(host_, port_);
        }
        return false;
    }

    Response receiveResponse() {
        std::vector<char> buffer(4096);
        std::string responseData;
        Response response;
        size_t contentLength = 0;
        size_t headerBytesReceived = 0;
        bool headersComplete = false;
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(responseTimeoutMs_);

        while (true) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                break;  // timeout (there was no timeout: a silent peer blocked forever — audit P1#7)
            }
            if (responseData.size() >= maxResponseSize_) {
                break;  // response size cap (previously uncapped, could OOM)
            }

            int waitMs = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            if (waitMs <= 0) break;
            if (connector_->waitReadable(waitMs) <= 0) {
                break;  // timeout or error
            }

            int bytesRead = connector_->receive(buffer.data(), buffer.size());
            if (bytesRead <= 0) {
                break;
            }

            responseData.append(buffer.data(), bytesRead);

            if (!headersComplete) {
                // Find the end-of-headers marker
                size_t headerEnd = responseData.find("\r\n\r\n");
                if (headerEnd != std::string::npos) {
                    headersComplete = true;
                    headerBytesReceived = headerEnd + 4;

                    // Parse the status line and headers
                    parseResponse(responseData.substr(0, headerEnd + 4), response);

                    // Get Content-Length
                    std::string lenStr = response.headers.get("Content-Length");
                    if (!lenStr.empty()) {
                        try {
                            const auto declared = std::stoull(lenStr);
                            if (declared > maxResponseSize_) {
                                // Over-cap declaration: the packet can never be valid
                                // and complete, so treat it as a protocol error —
                                // previously a giant value could wrap around in
                                // headerBytesReceived+contentLength and pass a partial
                                // frame off as a complete success packet (audit M5)
                                return Response::serverError("Response body too large");
                            }
                            contentLength = declared;
                        } catch (const std::exception&) {
                            contentLength = 0;  // garbage value: treat as bodyless (audit P1#7)
                        }
                    }

                    // If there is no Content-Length, or a complete response was received
                    if (contentLength == 0) {
                        break;
                    }
                }
            }

            // Check for completeness (a subtraction test to prevent wraparound — audit M5)
            if (headersComplete && contentLength > 0) {
                if (responseData.size() - headerBytesReceived >= contentLength) {
                    response.body = responseData.substr(headerBytesReceived, contentLength);
                    break;
                }
            }
        }

        return response;
    }

    void parseResponse(const std::string& headerData, Response& response) {
        std::istringstream iss(headerData);
        std::string line;

        // Status line
        if (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }

            // Parse "HTTP/1.1 200 OK"
            size_t pos1 = line.find(' ');
            if (pos1 != std::string::npos) {
                size_t pos2 = line.find(' ', pos1 + 1);
                if (pos2 != std::string::npos) {
                    // Status code (audit M5): the valid range is [100,599] (RFC 1xx–5xx
                    // classes). Garbage text (stoi throws) or an out-of-range code must
                    // not silently keep the default 200 OK — the calling side would
                    // consume it as a success packet (protocol confusion surface), so
                    // raise it upward with 500 failure semantics.
                    try {
                        const int statusCode = std::stoi(line.substr(pos1 + 1, pos2 - pos1 - 1));
                        response.status = (statusCode >= 100 && statusCode <= 599)
                                              ? static_cast<StatusCode>(statusCode)
                                              : StatusCode::InternalServerError;
                    } catch (const std::exception&) {
                        response.status = StatusCode::InternalServerError;
                    }
                }
            }
        }

        // Headers
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }

            if (line.empty()) {
                break;
            }

            size_t colonPos = line.find(':');
            if (colonPos != std::string::npos) {
                std::string key = line.substr(0, colonPos);
                std::string value = line.substr(colonPos + 1);

                // Trim leading/trailing whitespace
                size_t start = value.find_first_not_of(" \t");
                if (start != std::string::npos) {
                    value = value.substr(start);
                }

                response.headers.set(key, value);
            }
        }
    }

    std::unique_ptr<Connector> connector_;
    bool connected_ = false;
    std::string host_;
    uint16_t port_ = 0;
    uint32_t responseTimeoutMs_ = 5000;
    // Response size cap: a peer declaring an oversized Content-Length must not
    // accumulate without bound (audit P1#7)
    size_t maxResponseSize_ = 16 * 1024 * 1024;
};

std::unique_ptr<HttpClient> createHttpClient() {
    return std::make_unique<BuiltinHttpClient>();
}

//==============================================================================
// Convenience functions
//==============================================================================

// Parse http://host[:port]/path. Built-in client capability boundary (audit m1 —
// closing the "resolvable but not connectable" interface gap): IPv4 literals + TCP
// only, no TLS (https rejected), no DNS (domains rejected), no IPv6 (including
// bracketed forms rejected) — resolveHost only calls inet_pton(AF_INET) (see
// above), so any URL that parses can necessarily initiate a connection; domain /
// IPv6 will be opened up together when resolveHost gains DNS / AF_INET6 support.
// The original httpGet/httpPost ignored the url and always connected to
// localhost:80 — audit P1#7
bool parseUrl(const std::string& url, std::string& host, uint16_t& port, std::string& path) {
    std::string rest = url;
    if (rest.rfind("http://", 0) == 0) {
        rest = rest.substr(7);
    } else if (rest.rfind("https://", 0) == 0) {
        return false;  // TLS is not supported
    }

    size_t slash = rest.find('/');
    std::string authority = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    path = (slash == std::string::npos) ? "/" : rest.substr(slash);
    if (authority.empty()) {
        return false;
    }

    size_t colon = authority.rfind(':');
    if (colon != std::string::npos) {
        host = authority.substr(0, colon);
        try {
            const int parsed = std::stoi(authority.substr(colon + 1));
            if (parsed < 0 || parsed > 65535) {
                return false;
            }
            port = static_cast<uint16_t>(parsed);
        } catch (const std::exception&) {
            return false;
        }
    } else {
        host = authority;
    }

    // Capability boundary enforcement: IPv4 literals only (a domain/IPv6 would
    // "parse successfully but fail to connect")
    in_addr probe{};
    return !host.empty() && ::inet_pton(AF_INET, host.c_str(), &probe) == 1;
}

// Quickly create an HTTP GET request
Response httpGet(const std::string& url, uint32_t timeoutMs) {
    std::string host, path;
    uint16_t port = 80;
    if (!parseUrl(url, host, port, path)) {
        return Response::serverError("Invalid URL");
    }

    auto client = createHttpClient();
    if (!client->connect(host, port, timeoutMs)) {
        return Response::serverError("Connection failed");
    }

    auto response = client->get(path);
    client->disconnect();
    return response;
}

// Quickly create an HTTP POST request
Response httpPost(const std::string& url, const std::string& body,
                  const std::string& contentType,
                  uint32_t timeoutMs) {
    std::string host, path;
    uint16_t port = 80;
    if (!parseUrl(url, host, port, path)) {
        return Response::serverError("Invalid URL");
    }

    auto client = createHttpClient();
    if (!client->connect(host, port, timeoutMs)) {
        return Response::serverError("Connection failed");
    }

    auto response = client->post(path, body, contentType);
    client->disconnect();
    return response;
}

} // namespace http
} // namespace net
} // namespace apollo
