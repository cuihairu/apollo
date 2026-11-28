#include "apollo/net/link/tcp_transport.hpp"

#if !defined(_WIN32)

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>

namespace apollo::net::link {

namespace {

int set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return -1;
    }
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

// Read the peer address: the inbound accept face fills the connection endpoint
// from it. On failure the values stay empty (the endpoint degrades to unknown,
// without affecting transport semantics). ntohs is a macro on Darwin (its
// expansion contains a cast), so it cannot take a :: prefix.
void read_peer_endpoint(int fd, std::string& address, std::uint16_t& port) {
    ::sockaddr_storage ss{};
    ::socklen_t slen = sizeof ss;
    if (::getpeername(fd, reinterpret_cast<::sockaddr*>(&ss), &slen) != 0) {
        return;
    }
    char text[INET6_ADDRSTRLEN] = {0};
    if (ss.ss_family == AF_INET) {
        const auto* in4 = reinterpret_cast<const ::sockaddr_in*>(&ss);
        port = ntohs(in4->sin_port);
        if (::inet_ntop(AF_INET, &in4->sin_addr, text, sizeof text) != nullptr) {
            address = text;
        }
    } else if (ss.ss_family == AF_INET6) {
        const auto* in6 = reinterpret_cast<const ::sockaddr_in6*>(&ss);
        port = ntohs(in6->sin6_port);
        if (::inet_ntop(AF_INET6, &in6->sin6_addr, text, sizeof text) != nullptr) {
            address = text;
        }
    }
}

}  // namespace

// ---- TcpTransport ----

TcpTransport::TcpTransport(int fd) : fd_(fd) {
    set_nonblocking(fd_);
    // Interactive small-frame traffic: Nagle batching interacting with
    // delayed ACK produces pauses on the order of tens of milliseconds (hit
    // for real by this batch's TCP e2e gate) — Nagle is disabled by default
    // for inter-process game links.
    int one = 1;
    ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    read_peer_endpoint(fd_, peer_address_, peer_port_);
}

TcpTransport::~TcpTransport() {
    close();
}

int TcpTransport::releaseFd() {
    const int fd = fd_;
    fd_ = -1;  // Ownership has been handed over: closed() becomes true and the destructor will not close it (the record layer owns that)
    return fd;
}

int TcpTransport::read(std::uint8_t* buf, std::size_t cap) {
    if (fd_ < 0) {
        return -1;
    }
    for (;;) {
        const ssize_t n = ::recv(fd_, buf, cap, 0);
        if (n > 0) {
            return static_cast<int>(n);
        }
        if (n == 0) {
            return -1;  // EOF (FIN) — under this seam's contract a peer close has the same shape as an error
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        return -1;
    }
}

int TcpTransport::write(const std::uint8_t* data, std::size_t size) {
    if (fd_ < 0) {
        return -1;
    }
    for (;;) {
        // MSG_NOSIGNAL: the host pump model assumes nothing about the signal
        // face; broken pipes surface as a -1 return code.
        const ssize_t n = ::send(fd_, data, size, MSG_NOSIGNAL);
        if (n >= 0) {
            return static_cast<int>(n);  // Short writes are allowed — the remainder is retried by the link layer
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        return -1;
    }
}

void TcpTransport::close() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

// ---- TcpConnector ----

TcpConnector::~TcpConnector() {
    cancel();
}

bool TcpConnector::start(const std::string& host, std::uint16_t port, std::uint32_t timeout_ms,
                         std::uint64_t now_ms) {
    cancel();
    connect_timeout_ms_ = timeout_ms;

    ::addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    ::addrinfo* res = nullptr;
    if (::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 ||
        res == nullptr) {
        state_ = ConnectState::kFailed;
        failure_ = ConnectFailure::kSystemError;  // Name resolution failures count as system errors (M1 does not distinguish DNS)
        return false;
    }
    candidates_ = res;
    cursor_ = res;
    for (;;) {
        if (begin_current(now_ms)) {
            return true;
        }
        if (!advance_candidate()) {
            break;
        }
    }
    state_ = ConnectState::kFailed;
    failure_ = ConnectFailure::kSystemError;  // socket() unavailable for every candidate
    return false;
}

void TcpConnector::cancel() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    state_ = ConnectState::kIdle;
    free_candidates();
    first_err_ = 0;
}

void TcpConnector::free_candidates() {
    if (candidates_ != nullptr) {
        ::freeaddrinfo(candidates_);
        candidates_ = nullptr;
    }
    cursor_ = nullptr;
}

bool TcpConnector::advance_candidate() {
    cursor_ = (cursor_ != nullptr) ? cursor_->ai_next : nullptr;
    return cursor_ != nullptr;
}

bool TcpConnector::begin_current(std::uint64_t now_ms) {
    const int fd = ::socket(cursor_->ai_family, cursor_->ai_socktype, cursor_->ai_protocol);
    if (fd < 0) {
        return false;  // socket() unavailable: skip this candidate
    }
#if !defined(MSG_NOSIGNAL) && defined(SO_NOSIGPIPE)
    // Older platforms without MSG_NOSIGNAL: disable SIGPIPE at socket level
    // (the unified broken-pipe policy of audit C3)
    {
        int on = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
    }
#endif
    fd_ = fd;
    set_nonblocking(fd_);
    deadline_ms_ = now_ms + connect_timeout_ms_;
    if (::connect(fd_, cursor_->ai_addr, cursor_->ai_addrlen) == 0) {
        state_ = ConnectState::kConnected;  // Common on local loopback: connected immediately
    } else {
        state_ = ConnectState::kConnecting;  // EINPROGRESS: in flight, converged by drain_current
    }
    return true;
}

TcpConnector::PumpResult TcpConnector::drain_current(std::uint64_t now_ms) {
    if (state_ == ConnectState::kConnected) {
        return PumpResult::kConnected;
    }
    if (now_ms >= deadline_ms_) {
        if (first_err_ == 0) {
            first_err_ = ETIMEDOUT;
        }
        ::close(fd_);
        fd_ = -1;
        return PumpResult::kFailed;
    }

    ::pollfd pfd{};
    pfd.fd = fd_;
    pfd.events = POLLOUT;
    if (::poll(&pfd, 1, 0) <= 0) {
        return PumpResult::kInProgress;  // Not ready / interrupted by a signal: check again next pump cycle
    }
    int so_err = 0;
    ::socklen_t len = sizeof so_err;
    if (::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &so_err, &len) != 0) {
        so_err = errno;
    }
    if (so_err != 0) {
        if (first_err_ == 0) {
            first_err_ = so_err;
        }
        ::close(fd_);
        fd_ = -1;
        return PumpResult::kFailed;
    }
    state_ = ConnectState::kConnected;
    return PumpResult::kConnected;
}

TcpConnector::PumpResult TcpConnector::pump(std::uint64_t now_ms) {
    if (state_ == ConnectState::kConnected) {
        return PumpResult::kConnected;
    }
    if (state_ != ConnectState::kConnecting) {
        return state_ == ConnectState::kFailed ? PumpResult::kFailed : PumpResult::kInProgress;
    }
    for (;;) {
        const PumpResult r = drain_current(now_ms);
        if (r != PumpResult::kFailed) {
            return r;
        }
        // A failed candidate is not a death sentence: move to the next one (a
        // dual-stack hostname often lists ::1 first while the listener is
        // bound only to an IPv4 literal → ::1 refuses). Only when all
        // candidates are exhausted is the first errno reported as a typed
        // failure — errors remain data, and resolution order alone no longer
        // kills the whole dial.
        if (!advance_candidate() || !begin_current(now_ms)) {
            classify_failure(first_err_);
            return PumpResult::kFailed;
        }
    }
}

std::unique_ptr<ILinkTransport> TcpConnector::take_transport() {
    if (state_ != ConnectState::kConnected || fd_ < 0) {
        return nullptr;
    }
    auto t = std::make_unique<TcpTransport>(fd_);
    fd_ = -1;
    state_ = ConnectState::kIdle;
    return t;
}

void TcpConnector::classify_failure(int err) {
    switch (err) {
        case ECONNREFUSED:
        case ENETUNREACH:
        case EHOSTUNREACH:
        case EADDRNOTAVAIL:
            failure_ = ConnectFailure::kNoSuchPort;
            break;
        case ETIMEDOUT:
            failure_ = ConnectFailure::kTimedOut;
            break;
        default:
            failure_ = ConnectFailure::kSystemError;
            break;
    }
    state_ = ConnectState::kFailed;
}

// ---- Base assembly face (detail) ----

bool detail::listen_socket(const std::string& host, std::uint16_t port, int& fd_out,
                           std::uint16_t& port_out) {
    ::addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_PASSIVE;
    ::addrinfo* res = nullptr;
    if (::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 ||
        res == nullptr) {
        return false;
    }
    bool ok = false;
    for (::addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
        const int fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (::bind(fd, ai->ai_addr, ai->ai_addrlen) != 0 || ::listen(fd, 16) != 0) {
            ::close(fd);
            continue;
        }
        set_nonblocking(fd);
        fd_out = fd;
        ok = true;
        break;
    }
    ::freeaddrinfo(res);
    if (!ok) {
        return false;
    }

    ::sockaddr_storage ss{};
    ::socklen_t slen = sizeof ss;
    if (::getsockname(fd_out, reinterpret_cast<::sockaddr*>(&ss), &slen) == 0) {
        // ntohs is a macro on Darwin (its expansion contains a cast), so it
        // cannot take a :: prefix.
        port_out = ss.ss_family == AF_INET
                       ? ntohs(reinterpret_cast<sockaddr_in*>(&ss)->sin_port)
                       : ntohs(reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port);
    }
    return true;
}

int detail::accept_one(int listen_fd) {
    for (;;) {
        const int fd = ::accept(listen_fd, nullptr, nullptr);
        if (fd >= 0) {
            return fd;
        }
        if (errno == EINTR) {
            continue;
        }
        return -1;  // EAGAIN means none available; other connection-level errors are retried next pump cycle
    }
}

// ---- TcpListener ----

TcpListener::~TcpListener() {
    close();
}

bool TcpListener::start(const std::string& host, std::uint16_t port) {
    close();
    if (!detail::listen_socket(host, port, fd_, port_)) {
        return false;
    }
    return true;
}

std::unique_ptr<ILinkTransport> TcpListener::accept() {
    const int fd = fd_ >= 0 ? detail::accept_one(fd_) : -1;
    return fd >= 0 ? std::make_unique<TcpTransport>(fd) : nullptr;
}

void TcpListener::close() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    port_ = 0;
}

}  // namespace apollo::net::link

#endif  // !_WIN32
