#pragma once

// TLS base (a base-replacement piece for the net M1 core; seam discipline
// shared with transport.hpp — the link core contains no sockets, so a base
// replacement means swapping the ILinkTransport implementation. The link
// core stays pure std; OpenSSL enters only this target).
//
// Three mechanisms, all with zero internal threads (host-pump driven):
//   TlsServerContext  Loads a PEM certificate chain + private key (shared
//                     process-wide; load failures give a human-readable
//                     reason — a configuration error is not a transport error)
//   TlsListener       bind/listen (reusing the link detail assembly surface)
//                     + nonblocking accept; transports returned by accept
//                     finish SSL_accept before the first I/O
//   TlsTransport      TLS record layer over a connected fd (an
//                     ILinkTransport implementation): the handshake steps
//                     implicitly — read/write advance SSL_accept while the
//                     handshake is unfinished (WANT_READ/WANT_WRITE →
//                     return 0 and the host comes back next pump cycle),
//                     then switch to SSL_read/SSL_write
//
// Seam semantics strictly match transport.hpp: read → >0/0/-1; write → ≥0
// (short writes allowed: SSL_MODE_ENABLE_PARTIAL_WRITE +
// ACCEPT_MOVING_WRITE_BUFFER, compatible with the link layer's leftover
// retry) / -1; peer close_notify → -1 (in this seam, peer close and error
// look alike). The handshake carries an optional deadline (timed internally
// with steady_clock, 10s by default, 0 = unlimited): a hung half-open
// handshake does not consume pump-cycle resources. Fatals (deadline /
// protocol error / peer drop) are always -1 and the connection is voided
// immediately.
//
// M1 delivery surface: POSIX only (this TU is empty under _WIN32, the same
// discipline as the TCP base). Certificates/keys are supplied by deployment;
// the mechanism generates and embeds no credentials (§5.9 client security:
// credentials and secure transport are an explicit deployment integration).

#include "apollo/net/link/transport.hpp"
#include "apollo/net/link/link_manager.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#if !defined(_WIN32)

namespace apollo::net::tls {

class TlsServerContext;

// link LinkManagerConfig.accept_factory assembly surface (the injection seam
// that keeps OpenSSL out of the link core — consumers install this factory
// into the manager, and a bare fd from a passive accept is upgraded to the
// TLS server record layer, with semantics exactly matching
// TlsListener::accept). The factory takes ownership of the fd (including
// closing it on failure paths). The context must outlive the factory and all
// transports it produces (the factory captures its address — the same
// discipline as TlsListener capturing ctx on start).
std::function<std::unique_ptr<link::ILinkTransport>(int fd, const link::EndpointConfig&)>
make_tls_accept_factory(TlsServerContext& ctx, std::uint32_t handshake_timeout_ms = 10000);

// Server-side TLS context: loaded once, shared by listeners. The header leaks no OpenSSL types.
class TlsServerContext {
public:
    TlsServerContext();
    ~TlsServerContext();

    TlsServerContext(const TlsServerContext&) = delete;
    TlsServerContext& operator=(const TlsServerContext&) = delete;

    struct LoadResult {
        bool ok = false;
        std::string error;  // failure reason (missing file / parse failure / key-certificate mismatch)
    };

    // Load the PEM certificate chain and private key. A failure leaves the
    // existing load intact (idempotent reload semantics).
    LoadResult load(const std::string& cert_path, const std::string& key_path);

    bool loaded() const { return loaded_; }

private:
    friend class TlsListener;
    friend std::function<std::unique_ptr<link::ILinkTransport>(int, const link::EndpointConfig&)>
        make_tls_accept_factory(TlsServerContext&, std::uint32_t);
    void* ctx_ = nullptr;  // SSL_CTX* (created on construction; usable only after credentials load successfully)
    bool loaded_ = false;  // load-complete flag (ctx existing ≠ credentials loaded)
};

// TLS base listener: bind/listen semantics match TcpListener (port 0 = kernel
// assigns the port; read the actual port via port() after start).
class TlsListener {
public:
    TlsListener() = default;
    ~TlsListener();

    TlsListener(const TlsListener&) = delete;
    TlsListener& operator=(const TlsListener&) = delete;

    // Handshake deadline in milliseconds (10000 by default, 0 = unlimited).
    // Set before start to take effect.
    void setHandshakeTimeout(std::uint32_t ms) { handshake_timeout_ms_ = ms; }

    // Refused when the context is not loaded (false, the listener stays closed).
    bool start(TlsServerContext& ctx, const std::string& host, std::uint16_t port);

    // Nonblocking accept: nothing yet → nullptr; each returned transport carries its own handshake state.
    std::unique_ptr<link::ILinkTransport> accept();

    std::uint16_t port() const { return port_; }
    void close();
    bool listening() const { return fd_ >= 0; }

private:
    int fd_ = -1;
    std::uint16_t port_ = 0;
    void* ctx_ = nullptr;  // SSL_CTX* (captured from the context at start)
    std::uint32_t handshake_timeout_ms_ = 10000;
};

}  // namespace apollo::net::tls

#endif  // !_WIN32
