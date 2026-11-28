#pragma once

// TCP substrate (net M1 core · increment 5; net-abstraction §5.7 connector —
// modeled on Mercury TCPConnectionOpener).
//
// Three mechanisms, all with zero internal threads (driven by the host pump,
// same seam discipline as transport.hpp):
//   TcpTransport  non-blocking byte stream over an already-connected fd
//                 (ILinkTransport implementation)
//   TcpConnector  outbound connect state machine: non-blocking connect +
//                 POLLOUT + one-shot timeout; failures are classified into
//                 typed reasons by errno, the mechanism carries no retry
//                 (ECONNREFUSED/ENETUNREACH/EHOSTUNREACH → kNoSuchPort,
//                 timeout → kTimedOut; retry belongs to the Link manager —
//                 policy is not in the mechanism)
//   TcpListener   inbound accept: bind/listen + non-blocking accept (the M1
//                 accept face does not move auth forward — auth lives in the
//                 handshake layer's route_version/epoch check)
//
// M1 delivery surface: POSIX only (this TU is empty under _WIN32 — the Windows
// substrate is not part of the M1 core batch).
// Out of scope: certs/TLS (§5.9 belongs to the client segment), SO_REUSEPORT
// multi-process traffic splitting.
// Dual-stack hostnames: all getaddrinfo candidates are tried in order — a
// refused first candidate is not fatal (non-blocking connect on loopback
// always reports EINPROGRESS first, RST only surfaces on the next POLLOUT
// tick), converge candidate by candidate and report the first errno only when
// exhausted; no happy-eyeballs parallel probing.

#include "apollo/net/link/transport.hpp"

#include <cstdint>
#include <memory>
#include <string>

#if !defined(_WIN32)

#include <netdb.h>

namespace apollo::net::link {

// Seam implementation for an already-connected TCP fd. The fd is owned by
// this class (closed on destruction).
class TcpTransport : public ILinkTransport {
public:
    // Take over a raw fd (must be a connected socket; this class sets
    // O_NONBLOCK).
    explicit TcpTransport(int fd);
    ~TcpTransport() override;

    int read(std::uint8_t* buf, std::size_t cap) override;
    int write(const std::uint8_t* data, std::size_t size) override;
    void close() override;
    bool closed() const override { return fd_ < 0; }

    // Hand fd ownership to a record-layer wrapper (the TLS client/server
    // transport takes over the same fd): this object is immediately treated as
    // closed (closed()=true), must not read or write again; endpoint metadata
    // (peerAddress/peerPort) stays readable. Returns -1 = no fd left to hand
    // over.
    int releaseFd();

    // Peer address (captured once via getpeername at construction; the inbound
    // accept face derives connection endpoints from it — an fd-level reading
    // does not change over the lifetime, empty string/0 when unavailable).
    std::string peerAddress() const override { return peer_address_; }
    std::uint16_t peerPort() const override { return peer_port_; }

private:
    int fd_;
    std::string peer_address_;
    std::uint16_t peer_port_ = 0;
};

// Connect failure classification (§5.7: apollo naming of ECONNREFUSED/
// ENETUNREACH → NO_SUCH_PORT, ETIMEDOUT → TIMER_EXPIRED; typed reasons, no
// speculative throw).
enum class ConnectFailure {
    kNoSuchPort,   // nobody listening on the peer port / route unreachable
    kTimedOut,     // connect timed out (one-shot timer expired)
    kSystemError,  // other errno / name resolution failure
};

enum class ConnectState { kIdle, kConnecting, kConnected, kFailed };

// Outbound connect state machine (Mercury TCPConnectionOpener shape: the
// mechanism does not retry — failure yields a typed callback, the reconnect
// policy belongs to the Link manager). Usage:
//   start(host, port, timeout_ms, now_ms) → pump(now_ms) loop until
//   kConnected (take the transport via take_transport) / kFailed (see
//   failure() for the reason).
class TcpConnector {
public:
    TcpConnector() = default;
    ~TcpConnector();

    TcpConnector(const TcpConnector&) = delete;
    TcpConnector& operator=(const TcpConnector&) = delete;

    bool start(const std::string& host, std::uint16_t port, std::uint32_t timeout_ms,
               std::uint64_t now_ms);
    void cancel();

    enum class PumpResult { kInProgress, kConnected, kFailed };
    PumpResult pump(std::uint64_t now_ms);

    std::unique_ptr<ILinkTransport> take_transport();
    ConnectFailure failure() const { return failure_; }
    ConnectState state() const { return state_; }

private:
    void classify_failure(int err);
    void free_candidates();
    // Advance to the next candidate; false = candidates exhausted.
    bool advance_candidate();
    // Adopt the current candidate (non-blocking connect already initiated);
    // false = socket() unavailable, skip.
    bool begin_current(std::uint64_t now_ms);
    // Converge the current candidate: in progress / established / failed
    // (the first errno is recorded in first_err_).
    PumpResult drain_current(std::uint64_t now_ms);

    int fd_ = -1;
    ConnectState state_ = ConnectState::kIdle;
    ConnectFailure failure_ = ConnectFailure::kSystemError;
    std::uint64_t deadline_ms_ = 0;
    std::uint32_t connect_timeout_ms_ = 0;
    int first_err_ = 0;
    struct addrinfo* candidates_ = nullptr;  // candidate chain, owned by this
                                             // connector (released by cancel)
    struct addrinfo* cursor_ = nullptr;      // current candidate
};

// Inbound accept face. port 0 = kernel-assigned (read the actual port via
// port() after start — for tests).
class TcpListener {
public:
    TcpListener() = default;
    ~TcpListener();

    TcpListener(const TcpListener&) = delete;
    TcpListener& operator=(const TcpListener&) = delete;

    bool start(const std::string& host, std::uint16_t port);
    // Non-blocking accept: none yet → nullptr (the accept face does not
    // distinguish error details — M1 core prioritizes correctness, connection
    // level errors surface at the handshake/send-receive face).
    std::unique_ptr<ILinkTransport> accept();
    std::uint16_t port() const { return port_; }
    void close();
    bool listening() const { return fd_ >= 0; }

private:
    int fd_ = -1;
    std::uint16_t port_ = 0;
};

// Substrate assembly face (detail: not a public seam — the TCP/TLS substrates
// share one bind/listen/accept loop to avoid two implementations drifting.
// TLS substrate: see apollo::net::tls).
namespace detail {

// bind+listen (SO_REUSEADDR, listen backlog, set non-blocking, read back the
// port). Returns false = address resolution failure or in-use/system error.
// fd_out is closed by the caller.
bool listen_socket(const std::string& host, std::uint16_t port, int& fd_out,
                   std::uint16_t& port_out);

// Non-blocking accept of one raw fd: no connection yet or a connection-level
// error → -1.
int accept_one(int listen_fd);

}  // namespace detail

}  // namespace apollo::net::link

#endif  // !_WIN32