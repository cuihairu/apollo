#include "apollo/net/tls/tls_transport.hpp"

#if !defined(_WIN32)

#include "apollo/net/link/tcp_transport.hpp"

#include <openssl/err.h>
#include <openssl/ssl.h>

#include <arpa/inet.h>
#include <chrono>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdlib>

namespace apollo::net::tls {

namespace {

int set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return -1;
    }
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

// Peer address: endpoint capture shared with tcp_transport.cpp (one-shot
// read at fd level; left empty on failure, transport semantics unaffected).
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

// Handshake-state transport: both the read and write directions advance
// SSL_accept (the seam has no dedicated handshake entry, so the host pump can
// only step it through these two seams).
class TlsTransport final : public link::ILinkTransport {
public:
    TlsTransport(int fd, SSL_CTX* ctx, std::uint32_t handshake_timeout_ms)
        : fd_(fd), deadline_(std::chrono::steady_clock::now() +
                             std::chrono::milliseconds(handshake_timeout_ms)),
          has_deadline_(handshake_timeout_ms > 0) {
        set_nonblocking(fd_);
        int one = 1;
        ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        read_peer_endpoint(fd_, peer_address_, peer_port_);
        ssl_ = SSL_new(ctx);
        if (ssl_ != nullptr) {
            SSL_set_fd(ssl_, fd_);
            // The link layer's leftover-retry semantics require both "allow a
            // different buffer pointer when retrying the unsent remainder"
            // and "allow partial writes" — enable both modes, otherwise
            // OpenSSL reports a bad write retry.
            SSL_set_mode(ssl_, SSL_MODE_ENABLE_PARTIAL_WRITE |
                                   SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
        }
        if (ssl_ == nullptr) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    ~TlsTransport() override { close(); }

    int read(std::uint8_t* buf, std::size_t cap) override {
        if (ssl_ == nullptr) {
            return -1;
        }
        if (!handshake_done_) {
            if (!step_handshake()) {
                return -1;
            }
            if (!handshake_done_) {
                return 0;  // handshake unfinished: no plaintext yet
            }
        }
        ERR_clear_error();  // branch on the return code; do not consume the OpenSSL error queue
        const int n = SSL_read(ssl_, buf, static_cast<int>(cap));
        if (n > 0) {
            return n;
        }
        switch (SSL_get_error(ssl_, n)) {
            case SSL_ERROR_WANT_READ:
            case SSL_ERROR_WANT_WRITE:
                return 0;
            case SSL_ERROR_SYSCALL:
                // Treat EAGAIN as "nothing yet" (some versions don't fold it into WANT_READ); everything else is fatal.
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    return 0;
                }
                return -1;
            default:
                return -1;  // close_notify / protocol error / peer dropped
        }
    }

    int write(const std::uint8_t* data, std::size_t size) override {
        if (ssl_ == nullptr) {
            return -1;
        }
        if (!handshake_done_) {
            if (!step_handshake()) {
                return -1;
            }
            if (!handshake_done_) {
                return 0;  // handshake unfinished: defer this batch to the next pump cycle
            }
        }
        if (size == 0) {
            return 0;
        }
        ERR_clear_error();
        const int n = SSL_write(ssl_, data, static_cast<int>(size));
        if (n > 0) {
            return n;  // short write allowed — the link layer retries the remainder
        }
        return (SSL_get_error(ssl_, n) == SSL_ERROR_WANT_READ ||
                SSL_get_error(ssl_, n) == SSL_ERROR_WANT_WRITE)
                   ? 0
                   : -1;
    }

    void close() override {
        if (ssl_ != nullptr) {
            SSL_free(ssl_);
            ssl_ = nullptr;
        }
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    bool closed() const override { return ssl_ == nullptr; }
    bool isTls() const override { return true; }

    std::string peerAddress() const override { return peer_address_; }
    std::uint16_t peerPort() const override { return peer_port_; }

private:
    // false = fatal (connection is voided).
    bool step_handshake() {
        if (handshake_done_) {
            return true;
        }
        if (has_deadline_ && std::chrono::steady_clock::now() >= deadline_) {
            return fail();
        }
        ERR_clear_error();
        const int rc = SSL_accept(ssl_);
        if (rc == 1) {
            handshake_done_ = true;
            return true;
        }
        const int err = SSL_get_error(ssl_, rc);
        switch (err) {
            case SSL_ERROR_WANT_READ:
            case SSL_ERROR_WANT_WRITE:
                return true;  // not fatal; the host steps again next pump cycle
            case SSL_ERROR_SYSCALL:
                return (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                           ? true
                           : fail();
            default:
                return fail();  // protocol error / peer dropped: no retry; disconnect accounting belongs to the upper layer
        }
    }

    bool fail() {
        close();
        return false;
    }

    int fd_ = -1;
    SSL* ssl_ = nullptr;
    bool handshake_done_ = false;
    bool has_deadline_ = false;
    std::chrono::steady_clock::time_point deadline_{};
    std::string peer_address_;
    std::uint16_t peer_port_ = 0;
};

}  // namespace

// ---- TlsServerContext ----

TlsServerContext::TlsServerContext() {
    ctx_ = SSL_CTX_new(TLS_server_method());
}

TlsServerContext::~TlsServerContext() {
    if (ctx_ != nullptr) {
        SSL_CTX_free(static_cast<SSL_CTX*>(ctx_));
        ctx_ = nullptr;
    }
}

TlsServerContext::LoadResult TlsServerContext::load(const std::string& cert_path,
                                                    const std::string& key_path) {
    LoadResult out;
    // Load into a temporary context first and swap it in only after all checks
    // pass — on failure, leave the already-loaded credentials untouched.
    SSL_CTX* fresh = SSL_CTX_new(TLS_server_method());
    if (fresh == nullptr) {
        out.error = "tls context unavailable";
        return out;
    }
    ERR_clear_error();
    if (SSL_CTX_use_certificate_chain_file(fresh, cert_path.c_str()) != 1) {
        out.error = "certificate chain load failed: " + cert_path;
        SSL_CTX_free(fresh);
        return out;
    }
    ERR_clear_error();
    if (SSL_CTX_use_PrivateKey_file(fresh, key_path.c_str(), SSL_FILETYPE_PEM) != 1) {
        out.error = "private key load failed: " + key_path;
        SSL_CTX_free(fresh);
        return out;
    }
    ERR_clear_error();
    // Check key/certificate matching separately: a successful load with a
    // mismatch is a silent configuration error and must be rejected on the spot.
    if (SSL_CTX_check_private_key(fresh) != 1) {
        out.error = "certificate and private key do not match";
        SSL_CTX_free(fresh);
        return out;
    }
    SSL_CTX_free(static_cast<SSL_CTX*>(ctx_));
    ctx_ = fresh;
    loaded_ = true;
    out.ok = true;
    return out;
}

// ---- TlsListener ----

TlsListener::~TlsListener() {
    close();
}

bool TlsListener::start(TlsServerContext& ctx, const std::string& host, std::uint16_t port) {
    close();
    if (!ctx.loaded()) {
        return false;
    }
    if (!link::detail::listen_socket(host, port, fd_, port_)) {
        close();
        return false;
    }
    ctx_ = ctx.ctx_;
    return true;
}

std::unique_ptr<link::ILinkTransport> TlsListener::accept() {
    if (fd_ < 0 || ctx_ == nullptr) {
        return nullptr;
    }
    const int fd = link::detail::accept_one(fd_);
    if (fd < 0) {
        return nullptr;
    }
    return std::make_unique<TlsTransport>(fd, static_cast<SSL_CTX*>(ctx_),
                                          handshake_timeout_ms_);
}

void TlsListener::close() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    port_ = 0;
}

// ---- link manager accept assembly factory ----

std::function<std::unique_ptr<link::ILinkTransport>(int, const link::EndpointConfig&)>
make_tls_accept_factory(TlsServerContext& ctx, std::uint32_t handshake_timeout_ms) {
    SSL_CTX* borrowed = static_cast<SSL_CTX*>(ctx.ctx_);
    return [borrowed, handshake_timeout_ms](
               int fd, const link::EndpointConfig&) -> std::unique_ptr<link::ILinkTransport> {
        // Same semantics as TlsListener::accept: record-layer fatals (peer
        // doesn't handshake / bad stream / deadline) surface as -1 from seam
        // reads and writes; do not swallow them here.
        return std::make_unique<TlsTransport>(fd, borrowed, handshake_timeout_ms);
    };
}

}  // namespace apollo::net::tls

#endif  // !_WIN32
