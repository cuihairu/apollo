#include "apollo/net/link/interserver_link.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace apollo::net::link {

namespace {

// Hello protocol magic 'LINK' (owned by the handshake layer, unrelated to
// the frame-layer magic).
constexpr std::uint32_t kHelloProto = 0x4C494E4BU;

void store32(std::uint8_t* p, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        p[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
    }
}

void store64(std::uint8_t* p, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
    }
}

std::uint16_t get16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}

std::uint32_t get32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 |
           static_cast<std::uint32_t>(p[2]) << 16 | static_cast<std::uint32_t>(p[3]) << 24;
}

std::uint64_t get64(const std::uint8_t* p) {
    std::uint64_t v = 0;
    for (int i = 7; i >= 0; --i) {
        v = (v << 8) | p[i];
    }
    return v;
}

std::size_t business_wire_size(std::size_t body_size) {
    return kFrameHeaderSize + kFrameTailSize + 2 + body_size;  // 2 = u16 msg id
}

// Business-frame payload envelope: u16 LE id + payload (built once at fixed
// size, rather than growing through repeated push_back, to avoid the GCC 15
// -Wfree-nonheap-object false positive on the inlining path).
std::vector<std::uint8_t> make_business_payload(std::uint16_t msg_id, const std::uint8_t* body,
                                                std::size_t size) {
    std::vector<std::uint8_t> payload(2 + size);
    payload[0] = static_cast<std::uint8_t>(msg_id & 0xFF);
    payload[1] = static_cast<std::uint8_t>(msg_id >> 8);
    if (size > 0) {
        std::memcpy(payload.data() + 2, body, size);
    }
    return payload;
}

}  // namespace

std::uint64_t process_authority_epoch() {
    static const std::uint64_t epoch = static_cast<std::uint64_t>(
        std::chrono::system_clock::now().time_since_epoch().count());
    return epoch;
}

InterServerLink::InterServerLink(LinkConfig config)
    : config_(std::move(config)), watermark_(config_.watermark) {
    if (config_.authority_epoch == 0) {
        config_.authority_epoch = process_authority_epoch();  // Mint the process generation locally
    }
}

InterServerLink::~InterServerLink() {
    if (transport_) {
        transport_->close();
        transport_.reset();
    }
}

void InterServerLink::attach(std::unique_ptr<ILinkTransport> transport, std::uint64_t now_ms) {
    if (state_ == LinkState::kHandshaking || state_ == LinkState::kUp) {
        finish_down(LinkDownReason::kLocalClose);
    }
    transport_ = std::move(transport);
    parser_.reset();
    tx_buffer_.clear();
    tx_offset_ = 0;
    control_queue_.clear();
    control_bytes_ = 0;
    sent_count_ = 0;  // Resend all unacked reliable frames on this connection (the receive side dedups by epoch+seq as a backstop)
    state_ = LinkState::kHandshaking;
    last_rx_ms_ = now_ms;
    last_ping_ms_ = now_ms;
    cut_sustainer_.reset();
    queue_hello();
}

SendCode InterServerLink::send(std::uint16_t msg_id, const std::uint8_t* payload,
                               std::size_t size, SendClass cls) {
    if (cls == SendClass::kControl) {
        ++stats_.send_rejected;  // control is reserved by the link; callers cannot use it
        return SendCode::kBackPressured;
    }
    const std::uint64_t wire = business_wire_size(size);
    if (cls == SendClass::kDroppable) {
        // §5.7 OneWay default drop semantics: Droppable traffic is not queued
        // while disconnected (rejected outright).
        if (state_ != LinkState::kUp && state_ != LinkState::kHandshaking) {
            ++stats_.send_rejected;
            return SendCode::kBackPressured;
        }
        if (watermark_.admit(watermark_.level(queued_bytes()), SendClass::kDroppable, wire) !=
            SendCode::kAccepted) {
            ++stats_.send_rejected;
            return SendCode::kBackPressured;
        }
        QueuedFrame q;
        q.seq = next_seq_++;
        q.payload = make_business_payload(msg_id, payload, size);
        q.wire_size = wire;
        droppable_bytes_ += wire;
        droppable_queue_.push_back(std::move(q));
        return SendCode::kAccepted;
    }
    // Reliable: accepted even while disconnected (§5.7 in-flight table —
    // resent after reconnection).
    if (watermark_.admit(watermark_.level(queued_bytes()), SendClass::kReliable, wire) !=
        SendCode::kAccepted) {
        ++stats_.send_rejected;
        return SendCode::kBackPressured;
    }
    QueuedFrame q;
    q.seq = next_seq_++;
    q.payload = make_business_payload(msg_id, payload, size);
    q.wire_size = wire;
    reliable_bytes_ += wire;
    ++stats_.reliable_queued;
    reliable_queue_.push_back(std::move(q));
    return SendCode::kAccepted;
}

void InterServerLink::close(LinkDownReason reason) {
    if (state_ == LinkState::kHandshaking || state_ == LinkState::kUp) {
        finish_down(reason);
    }
}

bool InterServerLink::pump(std::uint64_t now_ms) {
    if (state_ != LinkState::kUp && state_ != LinkState::kHandshaking) {
        return false;
    }

    // Read side: drain until nothing is available or EOF. Any inbound frame,
    // including handshake frames, refreshes liveness.
    std::uint8_t buf[16 * 1024];
    for (;;) {
        const int n = transport_->read(buf, sizeof buf);
        if (n < 0) {
            finish_down(LinkDownReason::kPeerClosed);
            return false;
        }
        if (n == 0) {
            break;
        }
        const ParseOutcome out = parser_.feed(buf, static_cast<std::size_t>(n));
        for (const Frame& frame : out.frames) {
            last_rx_ms_ = now_ms;
            handle_frame(frame);
            if (state_ != LinkState::kUp && state_ != LinkState::kHandshaking) {
                return false;  // Frame handling triggered a disconnect (protocol error / mismatch)
            }
        }
        if (out.fatal) {
            finish_down(LinkDownReason::kProtocolError);
            return false;
        }
    }

    // Heartbeat: liveness is judged by timeout (same table during handshake —
    // the handshake timeout is this very gate).
    if (now_ms - last_rx_ms_ >= config_.heartbeat_timeout_ms) {
        finish_down(LinkDownReason::kHeartbeatTimeout);
        return false;
    }
    if (now_ms - last_ping_ms_ >= config_.heartbeat_interval_ms) {
        last_ping_ms_ = now_ms;
        enqueue_control(kCtrlPing, nullptr, 0);
    }

    // Sustained backpressure cut → disconnect (§4.2).
    cut_sustainer_.update(watermark_.level(queued_bytes()) == WatermarkLevel::kCut, now_ms);
    if (cut_sustainer_.sustained_for(now_ms, config_.cut_close_ms)) {
        finish_down(LinkDownReason::kBackpressureCut);
        return false;
    }

    flush(now_ms);
    return state_ == LinkState::kUp || state_ == LinkState::kHandshaking;
}

void InterServerLink::enqueue_control(std::uint8_t subtype, const std::uint8_t* body,
                                      std::size_t size) {
    std::vector<std::uint8_t> payload(1 + size);
    payload[0] = subtype;
    if (size > 0) {
        std::memcpy(payload.data() + 1, body, size);
    }
    const std::uint64_t wire = kFrameHeaderSize + kFrameTailSize + payload.size();
    if (watermark_.admit_control(queued_bytes(), control_bytes_, wire) != SendCode::kAccepted) {
        return;  // Control budget exhausted: drop (Hello/first Ack never reach it — budget is 16KiB)
    }
    control_bytes_ += wire;
    control_queue_.push_back(std::move(payload));
}

void InterServerLink::queue_hello() {
    const std::string& name = config_.self_name;
    std::vector<std::uint8_t> body(4 + 8 + 8 + 4 + name.size());
    std::uint8_t* p = body.data();
    store32(p, kHelloProto);
    store64(p + 4, config_.route_version);
    store64(p + 12, config_.authority_epoch);
    store32(p + 20, static_cast<std::uint32_t>(name.size()));
    if (!name.empty()) {
        std::memcpy(p + 24, name.data(), name.size());
    }
    enqueue_control(kCtrlHello, body.data(), body.size());
}

void InterServerLink::handle_frame(const Frame& frame) {
    if (is_control(frame)) {
        handle_control(frame);
    } else {
        handle_business(frame);
    }
}

void InterServerLink::handle_control(const Frame& frame) {
    if (frame.payload.empty()) {
        return;  // No subtype, cannot interpret — ignore (an empty frame is harmless)
    }
    const std::uint8_t* body = frame.payload.data() + 1;
    const std::size_t size = frame.payload.size() - 1;
    switch (frame.payload[0]) {
        case kCtrlHello:
            handle_hello(body, size);
            break;
        case kCtrlAck:
            handle_ack(body, size);
            break;
        case kCtrlPing:
            enqueue_control(kCtrlPong, nullptr, 0);
            break;
        case kCtrlPong:
            break;  // Liveness was already refreshed by the inbound frame
        default:
            finish_down(LinkDownReason::kProtocolError);  // Unknown subtype: the core stays strict
            break;
    }
}

void InterServerLink::handle_hello(const std::uint8_t* body, std::size_t size) {
    if (size < 4 + 8 + 8 + 4) {
        finish_down(LinkDownReason::kProtocolError);
        return;
    }
    if (get32(body) != kHelloProto) {
        finish_down(LinkDownReason::kProtocolError);
        return;
    }
    const std::uint64_t route_version = get64(body + 4);
    const std::uint64_t epoch = get64(body + 12);
    const std::uint32_t name_len = get32(body + 20);
    if (4 + 8 + 8 + 4 + name_len != size) {
        finish_down(LinkDownReason::kProtocolError);
        return;
    }
    // Accepted version set = {current generation} ∪ compat_route_versions
    // (N-1 compatibility window, sdk-contract §6 release window): old
    // generations inside the window handshake normally (the upper layer picks
    // its generation contract via peer_route_version), outside the window
    // they are still refused. The window is a two-sided declaration over the
    // release period (both ends open windows and cross-check each other) and
    // is withdrawn once converged.
    if (route_version != config_.route_version &&
        std::find(config_.compat_route_versions.begin(), config_.compat_route_versions.end(),
                  route_version) == config_.compat_route_versions.end()) {
        finish_down(LinkDownReason::kRouteVersionMismatch);
        return;
    }

    // Peer self-reported name (first element of the handshake triple;
    // overwritten by re-handshake on reconnect — the latest peer identity
    // wins).
    peer_name_.assign(reinterpret_cast<const char*>(body) + 24, name_len);
    peer_route_version_ = route_version;

    if (peer_epoch_seen_ && epoch != peer_epoch_) {
        // Peer restart (§5.7: an epoch mismatch is not a dropped connection):
        // clear the reliable queue (the old generation will never ack again),
        // reset the receive dedup watermark (the new generation's seq starts
        // from zero), and hand the event to the upper layer for a ruling.
        const std::uint64_t old = peer_epoch_;
        stats_.reliable_cleared += reliable_queue_.size();
        reliable_queue_.clear();
        reliable_bytes_ = 0;
        sent_count_ = 0;
        last_reliable_seq_ = 0;
        ack_watermark_ = 0;
        acked_seq_ = 0;
        ack_dirty_ = true;
        peer_epoch_ = epoch;
        rx_epoch_ = epoch;
        if (sink_.on_peer_restart) {
            sink_.on_peer_restart(old, epoch);
        }
    } else if (!peer_epoch_seen_) {
        peer_epoch_ = epoch;
        peer_epoch_seen_ = true;
        rx_epoch_ = epoch;
    }

    if (state_ == LinkState::kHandshaking) {
        state_ = LinkState::kUp;
        if (sink_.on_up) {
            sink_.on_up();
        }
    }
}

void InterServerLink::handle_ack(const std::uint8_t* body, std::size_t size) {
    if (size < 4) {
        finish_down(LinkDownReason::kProtocolError);
        return;
    }
    const std::uint32_t acked = get32(body);
    acked_seq_ = std::max(acked_seq_, acked);
    drain_acked(acked);
}

void InterServerLink::handle_business(const Frame& frame) {
    if (state_ != LinkState::kUp) {
        // A business frame before the handshake finishes = the peer broke
        // handshake discipline; the core disconnects strictly.
        finish_down(LinkDownReason::kProtocolError);
        return;
    }
    if (frame.payload.size() < 2) {
        finish_down(LinkDownReason::kProtocolError);
        return;
    }
    const std::uint16_t msg_id = get16(frame.payload.data());
    const std::uint8_t* data = frame.payload.data() + 2;
    const std::size_t size = frame.payload.size() - 2;

    const bool reliable = (frame.flags & kFlagReliable) != 0;
    if (reliable && frame.seq <= last_reliable_seq_) {
        // Duplicate frame (a resend hit the dedup watermark): count and drop
        // it, but still advance the ack watermark — reconnection convergence
        // relies on it (the peer's resent old frame buys a higher ack, and the
        // queue drains accordingly).
        ++stats_.dup_dropped;
        ack_watermark_ = std::max(ack_watermark_, frame.seq);
        ack_dirty_ = true;
        return;
    }

    if (dispatcher_.dispatch(msg_id, data, size) == DispatchResult::kDispatched) {
        ++stats_.dispatched;
    } else {
        ++stats_.dispatch_rejected;
    }

    if (reliable) {
        last_reliable_seq_ = frame.seq;
        ack_watermark_ = std::max(ack_watermark_, frame.seq);
        ack_dirty_ = true;
    }
}

void InterServerLink::drain_acked(std::uint32_t acked_seq) {
    while (!reliable_queue_.empty() && reliable_queue_.front().seq <= acked_seq) {
        reliable_bytes_ -= reliable_queue_.front().wire_size;
        reliable_queue_.pop_front();
        if (sent_count_ > 0) {
            --sent_count_;
        }
        ++stats_.reliable_acked;
    }
}

void InterServerLink::flush(std::uint64_t /*now_ms*/) {
    if (!transport_) {
        return;
    }
    if (ack_dirty_) {
        const std::uint8_t ack[4] = {
            static_cast<std::uint8_t>(ack_watermark_ & 0xFF),
            static_cast<std::uint8_t>((ack_watermark_ >> 8) & 0xFF),
            static_cast<std::uint8_t>((ack_watermark_ >> 16) & 0xFF),
            static_cast<std::uint8_t>((ack_watermark_ >> 24) & 0xFF),
        };
        enqueue_control(kCtrlAck, ack, sizeof ack);
        ack_dirty_ = false;
    }

    for (const auto& payload : control_queue_) {
        append_frame(tx_buffer_, 0, kFlagControl, payload);
    }
    control_queue_.clear();
    control_bytes_ = 0;

    if (state_ == LinkState::kUp) {
        // Business frames go on the wire only after the handshake completes:
        // restart detection (reading the peer's Hello → clear the queue)
        // necessarily precedes any business frame on this connection, so no
        // queued frame from the old generation can leak into the new one.
        // Reliable: send only what this connection has not sent yet; already
        // sent but unacked frames stay queued (resent in full on reconnect).
        while (sent_count_ < reliable_queue_.size()) {
            const QueuedFrame& q = reliable_queue_[sent_count_];
            append_frame(tx_buffer_, q.seq, kFlagReliable, q.payload);
            ++sent_count_;
        }

        // Droppable: dequeued as soon as serialized (fire-and-forget; losses
        // do not count).
        for (const QueuedFrame& q : droppable_queue_) {
            append_frame(tx_buffer_, q.seq, 0, q.payload);
        }
        droppable_queue_.clear();
        droppable_bytes_ = 0;
    }

    write_transport();
}

bool InterServerLink::write_transport() {
    while (tx_offset_ < tx_buffer_.size()) {
        const int n = transport_->write(tx_buffer_.data() + tx_offset_,
                                        tx_buffer_.size() - tx_offset_);
        if (n < 0) {
            finish_down(LinkDownReason::kTransportError);
            return false;
        }
        if (n == 0) {
            break;  // Seam temporarily unwritable: the remainder continues next pump cycle
        }
        tx_offset_ += static_cast<std::size_t>(n);
    }
    if (tx_offset_ >= tx_buffer_.size()) {
        tx_buffer_.clear();
        tx_offset_ = 0;
    }
    return true;
}

void InterServerLink::finish_down(LinkDownReason reason) {
    if (state_ != LinkState::kHandshaking && state_ != LinkState::kUp) {
        return;
    }
    stats_.droppable_dropped += droppable_queue_.size();
    droppable_queue_.clear();
    droppable_bytes_ = 0;
    control_queue_.clear();
    control_bytes_ = 0;
    tx_buffer_.clear();
    tx_offset_ = 0;
    if (transport_) {
        transport_->close();
        transport_.reset();
    }
    parser_.reset();
    cut_sustainer_.reset();
    ack_dirty_ = false;
    // Retained: reliable_queue_ (resend within the same epoch, with the
    // receive dedup watermark as the exactly-once backstop), the rx dedup
    // watermark, peer_epoch memory (the baseline for restart detection), and
    // ack_watermark_ (new frames continue acking from the existing watermark).
    // Clearing any of these should happen only on a peer restart (the
    // handle_hello epoch branch) or when the Link instance is rebuilt.
    state_ = LinkState::kDown;
    if (sink_.on_down) {
        sink_.on_down(reason);
    }
}

}  // namespace apollo::net::link
