#pragma once

// Transport seam (net M1 core, increment 4; the same seam discipline as
// offload_wire's IOffloadTransport: the link core contains no socket, and
// replacing the base means swapping in a different ILinkTransport
// implementation).
//
// Seam semantics = a non-blocking byte stream (the TCP projection):
//   read  → >0 byte count / 0 none available / -1 peer closed or error
//     (including a local close)
//   write → ≥0 bytes accepted (short writes allowed; the remainder is retried
//     by the link layer) / -1 error
//   after close, read/write always return -1.
// The peer address is optional endpoint metadata (filled by the TCP base,
// left empty by the in-memory seam — the inbound accept face uses it to
// build connection endpoints).
// Single-thread discipline (same as the offload stub): seam implementations
// spawn no internal threads; everything is driven by the host pump.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <utility>

namespace apollo::net::link {

class ILinkTransport {
public:
    virtual ~ILinkTransport() = default;
    virtual int read(std::uint8_t* buf, std::size_t cap) = 0;
    virtual int write(const std::uint8_t* data, std::size_t size) = 0;
    virtual void close() = 0;
    virtual bool closed() const = 0;

    virtual std::string peerAddress() const { return {}; }
    virtual std::uint16_t peerPort() const { return 0; }
    // Whether the record layer is TLS (plaintext TCP base / in-memory
    // loopback = false; a TLS base overrides to true — the link snapshot
    // observability face uses this to mark TLS status without pulling in
    // OpenSSL types).
    virtual bool isTls() const { return false; }
};

// In-memory loopback base (for tests / same-process assembly): write drops
// bytes straight into the peer's receive buffer; once the read side is
// drained, seeing the peer close means EOF (TCP FIN semantics: consume all
// remaining data first, then -1). No queue limit — backpressure is guarded by
// the link-layer watermark, the seam does not pre-empt it (same terms as the
// offload in-memory stub).
class LoopbackEndpoint : public ILinkTransport {
public:
    int read(std::uint8_t* buf, std::size_t cap) override {
        if (closed_) {
            return -1;
        }
        if (rx_.empty()) {
            return peer_ == nullptr || peer_->closed_ ? -1 : 0;
        }
        const std::size_t n = cap < rx_.size() ? cap : rx_.size();
        for (std::size_t i = 0; i < n; ++i) {
            buf[i] = rx_.front();
            rx_.pop_front();
        }
        return static_cast<int>(n);
    }

    int write(const std::uint8_t* data, std::size_t size) override {
        if (closed_ || peer_ == nullptr || peer_->closed_) {
            return -1;
        }
        if (size == 0) {
            return 0;
        }
        peer_->rx_.insert(peer_->rx_.end(), data, data + size);
        return static_cast<int>(size);
    }

    void close() override {
        closed_ = true;
        unlink();  // Detach the peer too: once this object is destroyed by
                   // transport_.reset(), the peer must not touch freed memory
                   // through peer_ (a UAF caught for real in macOS CI)
    }
    bool closed() const override { return closed_; }

    ~LoopbackEndpoint() override { unlink(); }

private:
    friend std::pair<std::unique_ptr<LoopbackEndpoint>, std::unique_ptr<LoopbackEndpoint>>
    make_loopback_pair();

    void unlink() {
        if (peer_ != nullptr) {
            peer_->peer_ = nullptr;
            peer_ = nullptr;
        }
    }

    std::deque<std::uint8_t> rx_;
    LoopbackEndpoint* peer_ = nullptr;
    bool closed_ = false;
};

inline std::pair<std::unique_ptr<LoopbackEndpoint>, std::unique_ptr<LoopbackEndpoint>>
make_loopback_pair() {
    auto a = std::make_unique<LoopbackEndpoint>();
    auto b = std::make_unique<LoopbackEndpoint>();
    a->peer_ = b.get();
    b->peer_ = a.get();
    return {std::move(a), std::move(b)};
}

}  // namespace apollo::net::link
