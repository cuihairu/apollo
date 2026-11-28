#pragma once

// InterServerLink (net M1 core · increment 4; net-abstraction §5.7 + §5.6 M1
// row).
//
// First-class facility for stable inter-process connections: attach an
// already-connected transport produced by dialing/accepting, and this class
// manages the handshake, heartbeat, dispatch by id, reliable queue (seq
// dedup + cumulative ack), four-level watermark backpressure, and disconnect
// events. Zero internal threads — everything is driven by the host
// pump(now_ms).
//
// Handshake triple (§5.7): process identity (component name) + route_version
// + authority_epoch. After both sides attach, each sends one Hello frame
// (control frame subtype 0):
//   route_version mismatch → disconnect (kRouteVersionMismatch);
//   peer epoch differs from what this Link instance last remembered →
//   on_peer_restart (the peer has restarted, ≠ a link bounce — the upper layer
//   clears state and renegotiates here, the framework does not do it for you).
//
// Reliable semantics (the minimal inter-process version of in-connection TCP
// ordering + seq continuation across reconnects):
//   Sender: a Reliable frame enters the unacknowledged queue (bounded by the
//   watermark capacity), seq assigned at enqueue time, monotonic per Link
//   instance (not reset across reconnects). Receiver: dedups reliable frames
//   by seq (≤ the dispatched watermark means a duplicate, dropped and counted)
//   and sends a cumulative Ack at the end of each pump; when the sender
//   receives the Ack it dequeues — after a link bounce (same epoch),
//   resending unacknowledged frames = exactly once; peer restart (epoch
//   changed) → clear the reliable queue + on_peer_restart for the upper layer
//   to rule on. Droppable (§5.7 OneWay default-drop semantics): no ack, no
//   dedup, queue cleared on disconnect.
//
// Backpressure (§4.2/§5.7): one Link, one set of watermarks, judged by the
// bytes occupied by the reliable+droppable queues; no server-to-server trim —
// at soft the Droppable queue starts rejecting new frames, at cut the
// Reliable queue freezes, Control uses its own small budget; cut sustained
// for cut_close_ms → disconnect (kBackpressureCut).
//
// Control frame subtypes (first payload byte): 0=Hello 1=Ack 2=Ping 3=Pong.
// Hello payload: u32 magic ('LINK') + u64 route_version + u64 authority_epoch
//               + u32 name length + name bytes.
// Ack payload: u32 highest acknowledged reliable seq (cumulative ack, §3 L2
// thinking).
// Ping/Pong payload: empty (any inbound frame refreshes liveness, pong is
// just a courtesy reply).
//
// Business frame payload: u16 LE msg id + payload (same envelope discipline
// as offload_wire; the id belongs to the contract, dispatch goes through the
// Dispatcher — route table/whitelist/handler are injected at assembly).

#include "apollo/net/link/dispatcher.hpp"
#include "apollo/net/link/frame.hpp"
#include "apollo/net/link/transport.hpp"
#include "apollo/net/link/watermark.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace apollo::net::link {

// Process generation self-minting (the default source when
// LinkConfig.authority_epoch = 0): the first call takes the system clock
// counter and caches it in-process — all links in the same process share one
// identifier. It is not a persistent authoritative generation and offers no
// cross-host uniqueness or monotonicity; hosts needing strong guarantees
// should configure it explicitly.
std::uint64_t process_authority_epoch();

enum class LinkState {
    kIdle,         // no transport attached
    kHandshaking,  // transport attached, Hello not yet exchanged
    kUp,           // handshake complete, business traffic can flow
    kDown,         // disconnected (can re-attach to reconnect)
};

enum class LinkDownReason {
    kLocalClose,           // local side actively called close
    kPeerClosed,           // peer closed (read EOF / write -1)
    kTransportError,       // transport-layer error
    kProtocolError,        // fatal frame validation (trailer check/over-limit)
    kHeartbeatTimeout,     // heartbeat timeout (including handshake timeout)
    kBackpressureCut,      // cut watermark sustained past timeout
    kRouteVersionMismatch, // handshake route_version mismatch
};

struct LinkEventSink {
    std::function<void()> on_up;
    std::function<void(LinkDownReason)> on_down;
    // Peer restart (epoch mismatch): old/new are the two epochs this Link
    // instance remembered in sequence.
    std::function<void(std::uint64_t old_epoch, std::uint64_t new_epoch)> on_peer_restart;
};

struct LinkConfig {
    std::string self_name;            // process identity (G-1 component name)
    std::uint64_t route_version = 0;  // handshake comparison (schema hash
                                      // prefix)
    // N-1 compatibility window (sdk-contract §6 release window): the accepted
    // set = {route_version} ∪ this table. During a rolling release both ends
    // carry a window (Hello cross-checks are ruled by each side's own accepted
    // set); once converged, the window is removed to restore the single-
    // version discipline. Empty = no window (current generation only,
    // behavior unchanged).
    std::vector<std::uint64_t> compat_route_versions;
    // Process generation (§5.7): 0 = process mints its own (system clock ns at
    // the first link-take time, one value for every link in the process).
    // Generations always increase → a process restart necessarily changes the
    // generation; the peer detects a restart by the change and clears stale
    // in-flight state for the old generation; a same-generation link bounce
    // does not clear it (exactly-once redelivery semantics). Explicit
    // non-zero values are used verbatim (restart-semantics unit tests inject
    // here).
    std::uint64_t authority_epoch = 0;
    WatermarkConfig watermark;
    std::uint64_t cut_close_ms = 5000;            // cut sustained → disconnect
    std::uint32_t heartbeat_interval_ms = 5000;   // idle ping interval
    std::uint32_t heartbeat_timeout_ms = 15000;   // no inbound frame
                                                  // (handshake included) →
                                                  // disconnect
    std::uint64_t max_reliable_bytes = 0;         // 0 = follow the watermark
                                                  // capacity
};

class InterServerLink {
public:
    explicit InterServerLink(LinkConfig config);
    ~InterServerLink();

    InterServerLink(const InterServerLink&) = delete;
    InterServerLink& operator=(const InterServerLink&) = delete;

    // Assembly face: attach the route table / domain whitelist / handler to
    // the internal dispatcher.
    Dispatcher& dispatcher() { return dispatcher_; }

    void set_sink(LinkEventSink sink) { sink_ = std::move(sink); }

    // Attach an already-connected transport (produced by the connector/
    // listener). Re-attach is allowed from kDown/kIdle (reconnect semantics);
    // re-attach preserves the reliable queue (resend unacknowledged frames
    // within the same epoch), clears droppable (§5.7 OneWay default-drop), and
    // resets heartbeat/protocol state. The remembered peer epoch survives
    // re-attachment (restart is detectable). Business frames go live only
    // after the handshake completes (kUp) — restart detection (reading the
    // peer's Hello clears the queue) necessarily precedes any business frame
    // crossing this connection.
    void attach(std::unique_ptr<ILinkTransport> transport, std::uint64_t now_ms);

    // Send entry point (the inter-process instance of the §2 four actions).
    // business payload = u16 id + payload, framed by this class. kControl is
    // reserved for the link itself; passing it externally counts as a reject.
    // kHandshaking/kUp accept and enqueue; kIdle/kDown accept Reliable only
    // (disconnect queueing, §5.7 in-flight table) — Droppable is rejected on
    // disconnect (a direct projection of default-drop semantics).
    SendCode send(std::uint16_t msg_id, const std::uint8_t* payload, std::size_t size,
                  SendClass cls);
    SendCode send(std::uint16_t msg_id, const std::vector<std::uint8_t>& payload,
                  SendClass cls) {
        return send(msg_id, payload.data(), payload.size(), cls);
    }

    // Host pump: read transport → parse frames → dispatch; flush the send
    // queue; tick heartbeat and cut timing. now_ms = monotonic milliseconds
    // (injected, testable); returns false = link is down.
    bool pump(std::uint64_t now_ms);

    // Active disconnect (the peer will see EOF).
    void close(LinkDownReason reason = LinkDownReason::kLocalClose);

    LinkState state() const { return state_; }
    std::uint64_t peer_epoch() const { return peer_epoch_; }
    // Highest reliable seq sent by this side that the peer has acknowledged
    // (0 = never acknowledged; monotonic within an epoch).
    std::uint32_t acked_seq() const { return acked_seq_; }
    // Highest reliable seq allocated by this side (0 = no reliable frame sent
    // yet). The difference from acked_seq() is the "sent, unacknowledged"
    // interval — the L2 session layer reports the missing_seq range from it.
    std::uint32_t last_sent_seq() const { return next_seq_ - 1; }
    // Peer self-reported name (component name carried in Hello; empty =
    // handshake incomplete). A 1:N receiving side uses it to file/route
    // (LinkManager passive fan-out keys on it).
    const std::string& peer_name() const { return peer_name_; }
    // route_version carried in the peer's Hello (0 = handshake incomplete/
    // rejected). During the compatibility window the upper layer uses it to
    // identify the peer's generation and select the matching decode contract
    // (sdk-contract §6: negotiation and companion decoder are validated as a
    // pair).
    std::uint64_t peer_route_version() const { return peer_route_version_; }
    const LinkConfig& config() const { return config_; }

    // Observation face (§5.6 M1 acceptance: backpressure visible, disconnect
    // detectable).
    struct Stats {
        std::uint64_t reliable_queued = 0;   // cumulative accepted Reliable
                                             // frames
        std::uint64_t reliable_acked = 0;    // cumulative confirmed dequeued
                                             // frames
        std::uint64_t droppable_dropped = 0; // frames dropped on disconnect
                                             // queue clear
        std::uint64_t send_rejected = 0;     // backpressure rejections
        std::uint64_t dup_dropped = 0;       // duplicate frames dropped by
                                             // receiver
        std::uint64_t dispatched = 0;        // dispatcher dispatched (mirror)
        std::uint64_t dispatch_rejected = 0; // dispatcher three-category
                                             // rejects total (mirror)
        std::uint64_t reliable_cleared = 0;  // unacknowledged frames cleared
                                             // on peer restart
    };
    const Stats& stats() const { return stats_; }
    std::uint64_t queued_bytes() const { return reliable_bytes_ + droppable_bytes_; }
    std::size_t reliable_pending() const { return reliable_queue_.size(); }
    // Whether the record layer is TLS (DASH-1 dashboard snapshot observation
    // face; no attached transport = false).
    bool isTls() const { return transport_ != nullptr && transport_->isTls(); }

private:
    struct QueuedFrame {
        std::uint32_t seq = 0;
        std::vector<std::uint8_t> payload;  // u16 LE msg id + payload (frame
                                            // payload verbatim)
        std::uint64_t wire_size = 0;        // bytes after framing (watermark
                                            // accounting contract)
    };

    // Control frame subtypes.
    static constexpr std::uint8_t kCtrlHello = 0;
    static constexpr std::uint8_t kCtrlAck = 1;
    static constexpr std::uint8_t kCtrlPing = 2;
    static constexpr std::uint8_t kCtrlPong = 3;

    void enqueue_control(std::uint8_t subtype, const std::uint8_t* body, std::size_t size);
    void queue_hello();
    void handle_frame(const Frame& frame);
    void handle_control(const Frame& frame);
    void handle_hello(const std::uint8_t* body, std::size_t size);
    void handle_business(const Frame& frame);
    void handle_ack(const std::uint8_t* body, std::size_t size);
    void flush(std::uint64_t now_ms);
    void drain_acked(std::uint32_t acked_seq);
    bool write_transport();
    void finish_down(LinkDownReason reason);

    LinkConfig config_;
    Dispatcher dispatcher_;
    LinkEventSink sink_;
    Stats stats_;

    LinkState state_ = LinkState::kIdle;
    std::unique_ptr<ILinkTransport> transport_;
    FrameParser parser_;

    // Send face: control / reliable (unacknowledged) / droppable three queues
    // plus the serialized remainder.
    std::deque<std::vector<std::uint8_t>> control_queue_;
    std::uint64_t control_bytes_ = 0;
    std::deque<QueuedFrame> reliable_queue_;
    std::uint64_t reliable_bytes_ = 0;
    std::deque<QueuedFrame> droppable_queue_;
    std::uint64_t droppable_bytes_ = 0;
    std::vector<std::uint8_t> tx_buffer_;
    std::size_t tx_offset_ = 0;
    Watermark watermark_;
    std::size_t sent_count_ = 0;  // reliable frames written on this connection
                                  // but unacknowledged (reset to zero on
                                  // reconnect)

    // seq allocation: monotonic per Link instance (continues across
    // reconnects; not reset — the receiver dedups on it).
    std::uint32_t next_seq_ = 1;

    // Handshake / peer identity.
    std::uint64_t peer_epoch_ = 0;
    bool peer_epoch_seen_ = false;  // whether this instance has received a
                                    // Hello (restart-detection baseline)
    std::string peer_name_;         // peer self-reported name (Hello; empty =
                                    // handshake incomplete)
    std::uint64_t peer_route_version_ = 0;  // peer generation (Hello; 0 =
                                            // handshake incomplete)

    // Receiver dedup / ack face (keyed by peer epoch; reset on epoch change).
    std::uint64_t rx_epoch_ = 0;
    std::uint32_t last_reliable_seq_ = 0;  // highest dispatched reliable seq
    std::uint32_t ack_watermark_ = 0;      // cumulative ack awaiting send
    bool ack_dirty_ = false;
    std::uint32_t acked_seq_ = 0;         // highest seq sent by this side that
                                          // the peer acknowledged

    // Heartbeat / cut timing.
    std::uint64_t last_rx_ms_ = 0;
    std::uint64_t last_ping_ms_ = 0;
    CutSustainer cut_sustainer_;
};

}  // namespace apollo::net::link