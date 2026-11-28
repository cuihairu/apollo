#pragma once

// TLS test support (self-signed certificate generation + non-blocking test client).
//
// Test-face only: certificates are self-signed on the fly via OpenSSL APIs and written to disk (no dependence on
// openssl CLI version-flag differences, no embedded repository credentials -- the mechanism layer does not generate certificates; what is generated here is a
// test fixture). The client uses TLS_client_method without chain verification -- certificate-chain/hostname verification
// is client acceptance (L49); foundation tests only prove server-side loading and transport semantics.

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <cstddef>
#include <cstdint>

// socket face and TlsClient are POSIX-only (Windows CI lacks these headers -- foundation/tests are batch-wide
// POSIX only; the certificate fixture remains usable on Windows, with the whole socket-face section absent).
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
#endif

#include <cstdio>
#include <cstring>
#include <string>

namespace tls_test_support {

// ---- Self-signed certificate fixture ----

struct CertPair {
    std::string cert_path;
    std::string key_path;
    std::string error;  // empty = success
};

inline bool write_pem(const std::string& path, int (*writer)(void*, FILE*), void* obj) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) {
        return false;
    }
    const bool ok = writer(obj, f) == 1;
    std::fclose(f);
    return ok;
}

// Self-sign an RSA-2048 certificate and write a PEM pair (CN=cn). Any failing step fails the whole thing with a reason.
inline CertPair generate_self_signed(const std::string& dir, const std::string& stem,
                                     const std::string& cn) {
    CertPair out;
    out.cert_path = dir + "/" + stem + ".crt.pem";
    out.key_path = dir + "/" + stem + ".key.pem";

    EVP_PKEY* pkey = nullptr;
    X509* x509 = nullptr;
    auto fail = [&](const char* why) {
        out.error = why;
        EVP_PKEY_free(pkey);
        X509_free(x509);
        return out;
    };

    EVP_PKEY_CTX* kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    if (kctx == nullptr || EVP_PKEY_keygen_init(kctx) <= 0 ||
        EVP_PKEY_CTX_set_rsa_keygen_bits(kctx, 2048) <= 0 ||
        EVP_PKEY_keygen(kctx, &pkey) <= 0) {
        EVP_PKEY_CTX_free(kctx);
        return fail("rsa keygen failed");
    }
    EVP_PKEY_CTX_free(kctx);

    x509 = X509_new();
    if (x509 == nullptr || X509_set_version(x509, 2) != 1 ||
        ASN1_INTEGER_set(X509_get_serialNumber(x509), 1) != 1) {
        return fail("x509 base failed");
    }
    X509_NAME* name = X509_get_subject_name(x509);
    if (X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>(cn.c_str()), -1,
                                   -1, 0) != 1 ||
        X509_set_issuer_name(x509, name) != 1 ||
        X509_gmtime_adj(X509_getm_notBefore(x509), -60) == nullptr ||
        X509_gmtime_adj(X509_getm_notAfter(x509), 3600) == nullptr ||
        X509_set_pubkey(x509, pkey) != 1 ||
        X509_sign(x509, pkey, EVP_sha256()) == 0) {
        return fail("x509 build/sign failed");
    }

    auto cert_writer = [](void* obj, FILE* f) { return PEM_write_X509(f, static_cast<X509*>(obj)); };
    auto key_writer = [](void* obj, FILE* f) {
        return PEM_write_PrivateKey(f, static_cast<EVP_PKEY*>(obj), nullptr, nullptr, 0, nullptr,
                                    nullptr);
    };
    if (!write_pem(out.cert_path, cert_writer, x509) ||
        !write_pem(out.key_path, key_writer, pkey)) {
        return fail("pem write failed");
    }
    X509_free(x509);
    EVP_PKEY_free(pkey);
    return out;
}

#if !defined(_WIN32)

// ---- Non-blocking TLS test client ----
//
// The server is a host-pump stepped handshake (mechanism has zero internal threads); a client that did a blocking
// SSL_connect would deadlock while waiting for the server flight -- the client likewise steps on WANT_READ/
// WANT_WRITE, and the test loop alternately pumps both sides.

class TlsClient {
public:
    ~TlsClient() { close(); }

    void close() {
        if (ssl_ != nullptr) {
            SSL_free(ssl_);
            ssl_ = nullptr;
        }
        if (ctx_ != nullptr) {
            SSL_CTX_free(ctx_);
            ctx_ = nullptr;
        }
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    // Non-blocking connect + first step of client handshake. Returns false on failure (error carries the reason).
    bool start(const std::string& host, std::uint16_t port, std::string& error) {
        ::addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        ::addrinfo* res = nullptr;
        if (::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 ||
            res == nullptr) {
            error = "resolve failed";
            return false;
        }
        fd_ = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        if (fd_ < 0) {
            ::freeaddrinfo(res);
            error = "socket failed";
            return false;
        }
        const int flags = ::fcntl(fd_, F_GETFL, 0);
        ::fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
        if (::connect(fd_, res->ai_addr, res->ai_addrlen) != 0 && errno != EINPROGRESS) {
            ::freeaddrinfo(res);
            error = "connect failed";
            return false;
        }
        ::freeaddrinfo(res);

        ctx_ = SSL_CTX_new(TLS_client_method());
        if (ctx_ == nullptr) {
            error = "ssl ctx failed";
            return false;
        }
        // Default SSL_VERIFY_NONE = self-signed fixture, no chain verification (foundation/entry tests);
        // if configureVerify ran before this call, install the trust anchor and set SSL_VERIFY_PEER -- verify
        // mode is copied into the SSL object at SSL_new time, so it must land on the ctx before SSL_new.
        SSL_CTX_set_verify(ctx_, verify_configured_ ? SSL_VERIFY_PEER : SSL_VERIFY_NONE,
                           nullptr);
        if (verify_configured_ &&
            SSL_CTX_load_verify_locations(ctx_, trust_anchor_.c_str(), nullptr) != 1) {
            error = "ca chain load failed: " + trust_anchor_;
            return false;
        }
        ssl_ = SSL_new(ctx_);
        if (ssl_ == nullptr || SSL_set_fd(ssl_, fd_) != 1) {
            error = "ssl set fd failed";
            return false;
        }
        if (!verify_host_.empty() && SSL_set1_host(ssl_, verify_host_.c_str()) != 1) {
            error = "verify host bind failed";
            return false;
        }
        return true;
    }

    // ---- Verification face (L61 WSS acceptance): off by default (self-signed fixture, no verification); installing a trust anchor turns on
    //      SSL_VERIFY_PEER, and binding a hostname brings up SNI plus subject/CN/SAN checks.
    //      Calling after start() still works (SSL_new has not yet started the handshake) -- in these tests it is always set
    //      after start() returns, before the first step().----

    // Verification config: trust anchor (PEM; a self-signed certificate may double as CA) + hostname (SNI and
    // subject/CN/SAN checks bound together). Must be called before start() -- SSL_new copies
    // the ctx verify mode into the SSL object; changing ctx afterwards silently does nothing (verify code is still
    // computed as usual but the handshake succeeds, which amounts to no verification). Already started returns false, so the caller
    // sees the wrong ordering immediately instead of getting an encrypted channel with no verification.
    bool configureVerify(const std::string& ca_pem_path, const std::string& host) {
        if (ssl_ != nullptr) {
            return false;  // an already-handshaking channel cannot be reconfigured (see note above)
        }
        trust_anchor_ = ca_pem_path;
        verify_host_ = host;
        verify_configured_ = true;  // start() installs the anchor and sets SSL_VERIFY_PEER when building ctx
        return true;
    }

    // X509 verification result: 0 = passed (or verification stage not reached); non-zero = verification error code.
    std::uint32_t verifyResult() const {
        return ssl_ != nullptr ? static_cast<std::uint32_t>(SSL_get_verify_result(ssl_)) : 0;
    }

    // Most recent OpenSSL error string (read after step() returns kFailed, for asserting "reason is readable").
    std::string lastError() const {
        char buf[512];
        const unsigned long code = ERR_get_error();
        if (code == 0) {
            return "";
        }
        ERR_error_string_n(code, buf, sizeof buf);
        return buf;
    }

    enum class Step { kInProgress, kConnected, kFailed };

    // Advance one step of connect/handshake: if connect is unfinished check POLLOUT first, then SSL_connect.
    Step step() {
        if (fd_ < 0 || ssl_ == nullptr) {
            return Step::kFailed;
        }
        if (!socket_connected_) {
            ::pollfd pfd{};
            pfd.fd = fd_;
            pfd.events = POLLOUT;
            if (::poll(&pfd, 1, 0) <= 0) {
                return Step::kInProgress;
            }
            int so_err = 0;
            ::socklen_t len = sizeof so_err;
            ::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &so_err, &len);
            if (so_err != 0) {
                return Step::kFailed;
            }
            socket_connected_ = true;
        }
        ERR_clear_error();
        const int rc = SSL_connect(ssl_);
        if (rc == 1) {
            return Step::kConnected;
        }
        const int err = SSL_get_error(ssl_, rc);
        return (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) ? Step::kInProgress
                                                                          : Step::kFailed;
    }

    // Blocking-style short read after connected (for single-step tests; WANT_* counts as 0). Returns >0 bytes,
    // 0 for none yet, -1 EOF/error.
    int read(std::uint8_t* buf, std::size_t cap) {
        ERR_clear_error();
        const int n = SSL_read(ssl_, buf, static_cast<int>(cap));
        if (n > 0) {
            return n;
        }
        const int err = SSL_get_error(ssl_, n);
        return (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) ? 0 : -1;
    }

    int write(const std::uint8_t* data, std::size_t size) {
        ERR_clear_error();
        const int n = SSL_write(ssl_, data, static_cast<int>(size));
        if (n > 0) {
            return n;
        }
        const int err = SSL_get_error(ssl_, n);
        return (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) ? 0 : -1;
    }

    // Raw fd escape hatch (garbage-handshake negative case: send non-probe bytes directly, bypassing the SSL layer).
    int socket_for_raw_probe() const { return fd_; }

private:
    int fd_ = -1;
    SSL_CTX* ctx_ = nullptr;
    SSL* ssl_ = nullptr;
    bool socket_connected_ = false;
    bool verify_configured_ = false;
    std::string trust_anchor_;
    std::string verify_host_;
};

#endif // !_WIN32

}  // namespace tls_test_support
