#pragma once
//
// GameConnection -- L2 session layer + L3 logic facade (net-abstraction.md §2/§3/§4).
//
// The sole entry point for game logic: send/subscribe/state/close, hiding link
// establishment, handshake, frame framing, heartbeat, seq-ack, watermarks, and
// cross-thread handoff. The link base is InterServerLink (the L1 carrier); this
// class adds a client-side session surface on top of it.
//
// L2 session surface:
//   - Four channel queues (§4.1): movement (unreliable, latest frame per id) /
//     attributes (reliable ordered, LOW may be trimmed) / events (reliable
//     ordered, never dropped) / control (independent small budget, never
//     frozen). Watermark criterion = per-channel ring bytes used (§4.2).
//   - Three return codes (§2): kAccepted / kTrimmedLow (enqueued but same-channel
//     low-priority frames were dropped to make room) / kBackPressured (rejected;
//     the caller degrades on its own).
//   - Scene-thread delivery (§3 thread model): pump only enqueues; handlers run
//     on the owning thread via drain_inbound() -- the prerequisite for lock-free
//     game logic.
//   - Resuming (§2/§3): reconnect in the same epoch within the resume window ->
//     kResuming -> on_resume (missing_seq range) -> kActive; expired / peer
//     restart = brand-new session.
//
// Transitional note: each pump flushes the four channel rings into link queues
// (the link's own watermark still serves as the transport-backpressure
// backstop); true L2-on-L0 (IO thread flushing rings directly) will converge
// with the client transport batch.

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "apollo/net/link/dispatcher.hpp"
#include "apollo/net/link/interserver_link.hpp"
#include "apollo/net/link/transport.hpp"
#include "apollo/net/link/watermark.hpp"

namespace apollo::net::gameconnection {

// §4.1 four channels (map to link SendClass: movement->kDroppable, others->kReliable).
enum class Channel {
    kMovement,    // Unreliable; only the latest per id (timestamp picks newest)
    kAttributes,  // Reliable ordered; LOW may be trimmed
    kEvents,      // Reliable ordered, never dropped; full ring pushes watermark
    kControl,     // Reliable; independent small queue prevents starvation
};

// Intra-channel priority (basis for attributes' trim/reject tiering).
enum class Priority {
    kLow,
    kNormal,
    kHigh,
};

// §2 session states. kResuming = reconnect recovery window (re-attach handshake
// plus resume callback execution); kClosed includes link kIdle (no transport attached).
enum class SessionState {
    kHandshaking,  // Handshake not complete (no resume candidate)
    kActive,       // Handshake complete; traffic can be sent/received
    kResuming,     // Reconnect recovery window
    kClosed,       // Disconnected / no transport attached
};

// §2 three return codes: enqueued / enqueued but same-channel low-priority frames
// dropped to make room (reported in result stats) / rejected (caller degrades on
// its own, e.g. skips this sync frame).
enum class SendCode {
    kAccepted,
    kTrimmedLow,
    kBackPressured,
};

// L2 session config: four channel ring capacities + delivery queue depth + resume window.
struct SessionConfig {
    std::uint64_t movement_capacity_bytes = 64 * 1024;
    std::uint64_t attributes_capacity_bytes = 256 * 1024;
    std::uint64_t events_capacity_bytes = 256 * 1024;
    std::uint64_t control_capacity_bytes = 16 * 1024;
    std::uint32_t inbound_queue_depth = 256;  // Scene-thread delivery queue depth (drop oldest on overflow)
    std::uint64_t resume_ttl_ms = 30000;      // Resume window (0 = recovery disabled)
};

// §2 resume callback payload: the missing_seq range = the reliable seq interval
// "sent but unacked" at disconnect (link same-epoch retransmission already
// guarantees exactly-once delivery; the upper layer decides snapshot resend based
// on the range, attribute-sync §6).
struct ResumeInfo {
    std::uint32_t first_missing_seq = 0;
    std::uint32_t last_missing_seq = 0;
    bool resumed = false;
};

struct SessionSink {
    std::function<void()> on_active;   // Handshake complete (fires for new and recovered sessions)
    std::function<void(const ResumeInfo&)> on_resume;  // Successful recovery path only
    std::function<void(apollo::net::link::LinkDownReason)> on_closed;
};

struct SessionStats {
    std::uint64_t trimmed_low_dropped = 0;   // Frames dropped to make room (TRIMMED_LOW)
    std::uint64_t movement_overwritten = 0;  // movement same-id overwrites
    std::uint64_t movement_dropped = 0;      // movement oldest-dropped on full ring
    std::uint64_t inbound_dropped = 0;       // Frames dropped on delivery-queue overflow
    std::uint64_t resumes = 0;               // Successful resumes
};

class GameConnection {
public:
    explicit GameConnection(apollo::net::link::LinkConfig config,
                            SessionConfig session_config = {});
    ~GameConnection();

    GameConnection(const GameConnection&) = delete;
    GameConnection& operator=(const GameConnection&) = delete;

    // Attach a connected transport (from a connector/listener). Reconnect = attach again.
    void attach(std::unique_ptr<apollo::net::link::ILinkTransport> transport,
                std::uint64_t now_ms);

    // Host pump: flush channel rings into the link (stop on link backpressure,
    // leave the remainder in the ring for the next pump) -> read transport /
    // split frames / enqueue for delivery / heartbeat and cut timing. false = link down.
    bool pump(std::uint64_t now_ms);

    // Scene-thread delivery: called on the owning thread, runs handlers queued
    // during pump (§3 thread model: callbacks only happen on the scene thread).
    // Overflow drops the oldest (counted in session_stats).
    void drain_inbound();

    // Sole send entry point. channel selects the four-channel semantics;
    // priority participates in attributes' trim/reject tiering (§4.2 behavior table).
    SendCode send(std::uint16_t msg_id, const std::vector<std::uint8_t>& payload,
                  Channel ch, Priority p);
    SendCode send(std::uint16_t msg_id, const std::uint8_t* payload, std::size_t size,
                  Channel ch, Priority p);

    // Subscribe (handler runs on the owning thread via drain_inbound(), not the pump thread).
    void subscribe(std::uint16_t msg_id, apollo::net::link::Dispatcher::Handler handler);

    // Route table and domain whitelist (injected at assembly time; none set = open by default).
    void set_route_table(const apollo::net::link::RouteTable* table);
    void allow_domain(std::string domain);

    // Session event surface (on_resume only on a same-epoch reconnect that succeeds within the window).
    void set_session_sink(SessionSink sink);

    SessionState state() const;

    // Explicit disconnect.
    void close(const std::string& reason);

    // Internal access (for tests / assembly).
    apollo::net::link::InterServerLink& link() { return link_; }
    const apollo::net::link::InterServerLink::Stats& stats() const { return link_.stats(); }
    const SessionStats& session_stats() const { return session_stats_; }
    // Per-channel ring bytes used (exposes the §4.2 watermark criterion).
    std::uint64_t channel_bytes(Channel ch) const;

private:
    struct Pending {
        std::uint16_t msg_id;
        Priority priority = Priority::kNormal;
        std::vector<std::uint8_t> payload;  // Application payload (excluding id envelope)
    };

    static constexpr std::size_t kWField = 2;  // u16 msg id envelope
    static std::uint64_t wire_size(std::size_t body_size) {
        return apollo::net::link::kFrameHeaderSize + apollo::net::link::kFrameTailSize +
               kWField + body_size;
    }

    struct ChannelQueue {
        std::deque<Pending> frames;
        std::uint64_t bytes = 0;
        std::uint64_t capacity = 0;
        apollo::net::link::Watermark wm{apollo::net::link::WatermarkConfig{}};
    };

    SendCode admit_movement(std::uint16_t msg_id, Pending&& f);
    SendCode admit_attributes(ChannelQueue& q, Priority p, std::uint64_t sz, Pending&& f);
    // events / control FIFO: freeze_at_cut = events (§4.2 reliable freeze row);
    // control is exempt.
    SendCode admit_fifo(ChannelQueue& q, Pending&& f, bool freeze_at_cut);
    void flush_channels();
    bool forward_front(ChannelQueue& q, apollo::net::link::SendClass cls);
    void on_link_up();
    void on_link_down(apollo::net::link::LinkDownReason reason);

    apollo::net::link::InterServerLink link_;
    SessionConfig cfg_;
    SessionSink sink_;
    SessionStats session_stats_;

    ChannelQueue queues_[4];  // kMovement/kAttributes/kEvents/kControl

    // Scene-thread delivery queue (produced by pump thread, consumed by owning
    // thread -- this class's cross-thread surface).
    struct Inbound {
        std::uint16_t msg_id;
        std::vector<std::uint8_t> payload;
    };
    std::mutex inbound_mutex_;
    std::deque<Inbound> inbound_queue_;
    std::unordered_map<std::uint16_t, apollo::net::link::Dispatcher::Handler> handlers_;

    // Resume bookkeeping (snapshotted at disconnect, decided after the reconnect handshake).
    std::uint64_t last_pump_ms_ = 0;
    bool ever_up_ = false;
    bool resume_pending_ = false;
    bool resuming_now_ = false;  // Inside the on_resume callback (as seen by state())
    std::uint64_t epoch_at_down_ = 0;
    std::uint64_t down_ms_ = 0;
    std::uint32_t missing_lo_ = 0;
    std::uint32_t missing_hi_ = 0;
};

}  // namespace apollo::net::gameconnection
