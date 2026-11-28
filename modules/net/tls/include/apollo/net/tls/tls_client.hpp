#pragma once

// Client-side TLS surface (the outbound leg of §5.9 "credentials and
// secure transport are explicit deployment integration").
//
// Three mechanisms symmetric with the server-side surface, all with zero
// internal threads (host-pump driven; the same seam discipline as
// ILinkTransport):
//   TlsClientContext    loads the PEM trust anchor (CA chain); the
//                       verification toggle is explicit (default on)
//   TlsClientTransport  TLS record layer over an already-connected fd
//                       (ILinkTransport implementation): SSL_connect steps
//                       implicitly (read/write advance while the handshake
//                       is unfinished), then switch to SSL_read/SSL_write;
//                       seam semantics fully identical to the server-side
//                       TlsTransport (read >0/0/-1, write ≥0 short write /
//                       -1, peer close_notify → -1)
//
// Verification discipline (no counterpart on the server surface; it exists
// only on the client side): the chain and the hostname are admission
// prerequisites.
//   Certificate chain not covered by the trust anchor → the handshake is
//   fatal, verifyResult() = the X509 verification code, and no connected
//   transport is produced; hostname mismatch against the certificate
//   subject (CN/SAN) → equally fatal. failureReason() gives a
//   human-readable reason; the mechanism never swallows errors. For local
//   debugging setVerifyEnabled(false) turns it off explicitly (never in
//   production: when off, it neither admits unverified certificates nor
//   binds the hostname; the behavior equals a plaintext socket).
//
// Not done here: the outbound connection state machine (link::TcpConnector
// belongs to the link module; TLS wrapping is wired up by the caller once it
// holds the fd); certificate pinning (pinned fingerprint); client private
// key / mTLS (the server does not request client certificates).
//
// M1 deliverable surface: POSIX only (this TU is empty under _WIN32, the
// same discipline as the server base). Certificates are supplied by the
// deployment; the mechanism neither generates nor embeds any credentials.

#include "apollo/net/link/transport.hpp"
#include "apollo/net/link/link_manager.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#if !defined(_WIN32)

namespace apollo::net::tls {

class TlsClientContext;

// Assembly surface for link LinkManagerConfig.dial_factory (the injection
// seam that keeps OpenSSL out of the link kernel — the consumer installs
// this factory into the manager; once an active dial's TCP is connected, the
// bare fd is swapped for the TLS client record layer; if chain + hostname
// verification fails, the transport is voided on the spot and the link is
// treated as disconnected and redialed). Verification target = the endpoint
// host (the LinkManagerConfig dial address; when connecting straight to an
// IP literal, the certificate must carry that IP as a SAN to pass —
// otherwise deployment should switch to a hostname endpoint). The context
// must outlive the factory and every transport it produces (the factory
// captures its address).
std::function<std::unique_ptr<link::ILinkTransport>(int fd, const link::EndpointConfig&)>
make_tls_dial_factory(TlsClientContext& ctx, std::uint32_t handshake_timeout_ms = 10000);

// Client TLS context: loaded once, shared across listeners/connections.
// The header leaks no OpenSSL types.
class TlsClientContext {
public:
    TlsClientContext();
    ~TlsClientContext();

    TlsClientContext(const TlsClientContext&) = delete;
    TlsClientContext& operator=(const TlsClientContext&) = delete;

    struct LoadResult {
        bool ok = false;
        std::string error;  // failure reason (missing file / parse failure)
    };

    // Load a PEM trust anchor (CA chain, may contain multiple certificates).
    // On failure the existing load is left untouched (idempotent re-load
    // semantics, same contract as the server-side load).
    LoadResult loadCaFile(const std::string& ca_path);

    // Verification toggle (default on). Disabling is for local debugging
    // only — never disable in production: with it off neither the chain nor
    // the hostname is verified and the transport equals plaintext.
    void setVerifyEnabled(bool enabled) { verify_enabled_ = enabled; }
    bool verifyEnabled() const { return verify_enabled_; }

    bool loaded() const { return loaded_; }

private:
    friend class TlsClientTransport;
    friend std::function<std::unique_ptr<link::ILinkTransport>(int, const link::EndpointConfig&)>
        make_tls_dial_factory(TlsClientContext&, std::uint32_t);
    void* ctx_ = nullptr;  // SSL_CTX* (created at construction, usable only
                           // after credentials are loaded successfully)
    bool loaded_ = false;  // trust anchor load-complete flag
    bool verify_enabled_ = true;
};

// Client TLS record layer (ILinkTransport seam implementation). The fd is
// owned by this class (closed on destruction).
class TlsClientTransport final : public link::ILinkTransport {
public:
    // Take over an already-connected bare fd (this class sets O_NONBLOCK).
    // host = hostname verification target (also used as SNI); empty string =
    // verify the chain only, no hostname binding (allowed only when the
    // deployer explicitly forgoes hostname binding).
    TlsClientTransport(int fd, TlsClientContext& ctx, const std::string& host,
                       std::uint32_t handshake_timeout_ms = 10000);
    ~TlsClientTransport() override;

    int read(std::uint8_t* buf, std::size_t cap) override;
    int write(const std::uint8_t* data, std::size_t size) override;
    void close() override;
    bool closed() const override { return ssl_ == nullptr; }
    bool isTls() const override { return true; }

    std::string peerAddress() const override { return peer_address_; }
    std::uint16_t peerPort() const override { return peer_port_; }

    // Whether the handshake is complete (the sole basis on which the host
    // dial state machine decides it can send/receive).
    bool handshakeDone() const { return handshake_done_; }

    // Verification outcome: 0 = passed or the verification stage not reached
    // yet; non-zero = X509 verification error code (peer self-signed and not
    // in the trust anchor → X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT;
    // CA-issued chain missing an intermediate certificate →
    // X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY; hostname mismatch →
    // X509_V_ERR_HOSTNAME_MISMATCH).
    std::uint32_t verifyResult() const { return verify_result_; }
    // Human-readable failure reason (non-empty after a verification failure
    // or a fatal handshake).
    std::string failureReason() const { return failure_reason_; }

private:
    // false = fatal (connection already voided).
    bool step_handshake();
    bool fail();

    int fd_ = -1;
    void* ssl_ = nullptr;  // SSL*
    bool handshake_done_ = false;
    bool has_deadline_ = false;
    std::uint32_t verify_result_ = 0;
    std::string failure_reason_;
    std::chrono::steady_clock::time_point deadline_{};
    std::string peer_address_;
    std::uint16_t peer_port_ = 0;
};

}  // namespace apollo::net::tls

#endif  // !_WIN32
