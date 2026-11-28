#include "gateway/ingress/ws_client_ingress_server.hpp"

#if !defined(_WIN32)

#include "apollo/core/log/log_manager.h"
#include "apollo/net/link/frame.hpp"
#include "apollo/net/link/tcp_transport.hpp"
#include "apollo/net/tls/tls_transport.hpp"
#include "apollo/net/ws/frame.hpp"
#include "apollo/net/ws/handshake.hpp"

#include <algorithm>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gateway {

namespace netlink = apollo::net::link;
namespace netws = apollo::net::ws;

namespace {

apollo::core::log::Logger& glog() {
    return *apollo::core::log::global_log_manager().createLogger("gateway_ws_ingress");
}

// Cross-thread handoff face: send/close enqueue from any thread, the pump
// thread dequeues and lands them on the transport (same as the TCP ingress).
struct HandedOp {
    ConnectionID connectionId{0};
    bool isClose{false};
    DisconnectReason closeReason{DisconnectReason::TransportError};
    std::vector<std::uint8_t> payload;
};

// Observer events: accumulated then fired inside the pump thread — an observer
// callback may re-enter send/close, so it must not be fired synchronously while
// the connection table is being traversed.
struct ObserverEvent {
    enum class Kind { kOpened, kPacket, kClosed };

    Kind kind{Kind::kClosed};
    ConnectionID connectionId{0};
    ClientEndpoint endpoint;
    DisconnectReason reason{DisconnectReason::TransportError};
    std::vector<std::uint8_t> payload;
};

// Backstop for stalled reject replies/close receipts: when the peer does not
// read the socket, the residual bytes cannot all be written (0 once the kernel
// buffer is full); after N pump beats the connection is forcibly torn down and
// is not left in the connection table.
inline constexpr std::uint32_t kStalledTxPumpLimit = 500;

// Bounded-backlog constants come from the shared face (client_ingress_server.hpp,
// same as the TCP ingress).

struct WsIngressConnection {
    ConnectionID id{0};
    ClientEndpoint endpoint;
    std::unique_ptr<netlink::ILinkTransport> transport;
    netws::HandshakeParser handshake;
    netws::FrameParser frames;
    netlink::FrameParser netframes;
    std::vector<std::uint8_t> tx;  // outbound residual (101/400/control replies/game frames), pump-thread exclusive
    std::vector<std::uint8_t> netframe;  // staging buffer for assembling the link frame on send (pump-thread exclusive)
    std::uint32_t nextSeq{1};
    bool upgraded{false};      // upgrade complete (101 replied)
    bool closing{false};
    DisconnectReason closeReason{DisconnectReason::TransportError};
    std::uint32_t stalledPumps{0};  // pump count while closing with residual bytes unwritable
};

class WsClientIngressServer final : public ClientIngressServer {
public:
    explicit WsClientIngressServer(WsIngressConfig config)
        : config_(std::move(config)), nextConnectionId_(config.connectionIdBase + 1) {}

    void start() override {
        if (!config_.tls) {
            // Cleartext ws: TcpListener base.
            if (!tcpListener_.start(config_.host, config_.port)) {
                throw std::runtime_error("Failed to bind ws client ingress on "
                                         + config_.host + ":" + std::to_string(config_.port));
            }
        } else {
            // wss: TlsListener base (refused when the context is not loaded —
            // credentials are an explicit deployment integration).
            if (!tlsListener_.start(*config_.tls, config_.host, config_.port)) {
                throw std::runtime_error("Failed to bind wss client ingress on "
                                         + config_.host + ":" + std::to_string(config_.port)
                                         + " (tls context not loaded or bind refused)");
            }
        }
        started_ = true;
        glog().info("ws client ingress listening on " + config_.host + ":"
                    + std::to_string(listenPort()) + " path " + config_.path
                    + (config_.tls ? " (wss)" : " (ws)"));
    }

    void stop() override {
        // Same precondition contract as the TCP ingress: the host stops the
        // pump-driving thread before calling stop.
        if (!started_) {
            return;
        }
        close_listener();
        for (auto& [id, conn] : connections_) {
            conn->transport->close();
            if (conn->upgraded) {
                // Half-open handshake sockets torn down pre-upgrade produce no events.
                ObserverEvent event;
                event.kind = ObserverEvent::Kind::kClosed;
                event.connectionId = id;
                event.reason = DisconnectReason::NormalClose;
                events_.push_back(std::move(event));
            }
        }
        connections_.clear();
        {
            std::lock_guard<std::mutex> lock(handoffMutex_);
            handoff_.clear();
        }
        started_ = false;
        fire_events();
    }

    void pump() override {
        if (!started_) {
            return;
        }

        drain_handoff();
        accept_new();
        io_round();
        reap_closed();
        fire_events();
    }

    std::uint16_t listenPort() const override {
        return started_ ? (config_.tls ? tlsListener_.port() : tcpListener_.port()) : 0;
    }

    // Drain face (same as the P4 drain batch): closing the listener = new
    // connections rejected at the kernel layer; existing connections are served
    // as usual.
    void beginDrain() override {
        if (!started_ || draining_) {
            return;
        }
        draining_ = true;
        close_listener();
        glog().info("ws client ingress drain begun: listener closed, " +
                    std::to_string(activeConnections()) +
                    " existing connections served");
    }

    std::size_t activeConnections() const override {
        std::size_t n = 0;
        for (const auto& [id, conn] : connections_) {
            if (conn->upgraded && !conn->closing) {
                ++n;  // active = upgraded sessions (half-open handshake sockets do not count)
            }
        }
        return n;
    }

    std::vector<ConnectionID> connectionIds() const override {
        std::vector<ConnectionID> ids;
        ids.reserve(connections_.size());
        for (const auto& [id, conn] : connections_) {
            if (conn->upgraded && !conn->closing) {
                ids.push_back(id);
            }
        }
        return ids;
    }

    void send(ConnectionID connectionId, std::span<const std::uint8_t> payload) override {
        std::lock_guard<std::mutex> lock(handoffMutex_);
        handoff_.push_back(HandedOp{connectionId, false,
                                    DisconnectReason::TransportError,
                                    {payload.begin(), payload.end()}});
        // Bounded backlog: when the handoff face hits the cap, drop the oldest
        // (same discipline as the TCP ingress).
        while (handoff_.size() > kMaxHandoffOps) {
            handoff_.pop_front();
            glog().warning("ws ingress handoff at cap, dropping oldest queued op");
        }
    }

    void close(ConnectionID connectionId, DisconnectReason reason) override {
        std::lock_guard<std::mutex> lock(handoffMutex_);
        handoff_.push_back(HandedOp{connectionId, true, reason, {}});
    }

    void setObserver(IClientIngressObserver* observer) override { observer_ = observer; }

private:
    void close_listener() {
        if (config_.tls) {
            tlsListener_.close();
        } else {
            tcpListener_.close();
        }
    }

    void drain_handoff() {
        std::deque<HandedOp> ops;
        {
            std::lock_guard<std::mutex> lock(handoffMutex_);
            ops.swap(handoff_);
        }
        for (auto& op : ops) {
            const auto it = connections_.find(op.connectionId);
            if (it == connections_.end() || it->second->closing) {
                continue;  // late op: connection already gone, drop on the floor (session-race tolerance)
            }
            if (op.isClose) {
                mark_closed(*it->second, op.closeReason);
                continue;
            }
            if (op.payload.size() > netlink::kMaxPayload) {
                glog().warning("drop oversize outbound payload (" +
                               std::to_string(op.payload.size()) + " bytes)");
                continue;
            }
            auto& conn = *it->second;
            if (!conn.upgraded) {
                continue;  // non-upgraded connections carry no game outbound traffic (pre-upgrade only the handshake is answered)
            }
            // Outbound = link Frame wrapped into a ws binary message (same wire
            // shape, one extra layer of framing).
            conn.netframe.clear();
            netlink::append_frame(conn.netframe, conn.nextSeq++, 0, op.payload);
            netws::append_frame(conn.tx, netws::OpCode::kBinary, conn.netframe);
            flush_tx(conn);
        }
    }

    void accept_new() {
        if (draining_) {
            return;  // no new connections while draining
        }
        for (;;) {
            std::unique_ptr<netlink::ILinkTransport> transport =
                config_.tls ? tlsListener_.accept() : tcpListener_.accept();
            if (!transport) {
                break;
            }
            if (max_capacity()) {
                glog().warning("ws client ingress at capacity, dropping incoming connection");
                transport->close();
                continue;
            }
            auto conn = std::make_unique<WsIngressConnection>();
            conn->endpoint = ClientEndpoint{transport->peerAddress(), transport->peerPort()};
            conn->transport = std::move(transport);
            // Note: accept consumes an id (ids are never reclaimed/reused); the
            // Open event is deferred until the upgrade is admitted.
            conn->id = nextConnectionId_++;
            connections_.emplace(conn->id, std::move(conn));
        }
    }

    bool max_capacity() const {
        return config_.maxConnections != 0 && connections_.size() >= config_.maxConnections;
    }

    void io_round() {
        for (auto& [id, conn] : connections_) {
            if (conn->closing) {
                // Disconnect in flight: only flush the residual (400 rejection /
                // close receipt), do not read further.
                if (!conn->tx.empty()) {
                    flush_tx(*conn);
                    if (!conn->tx.empty() && ++conn->stalledPumps > kStalledTxPumpLimit) {
                        glog().warning("ws closing reply stalled, dropping connection");
                        conn->tx.clear();
                    }
                }
                continue;
            }
            flush_tx(*conn);
            if (conn->closing) {
                continue;
            }
            if (conn->upgraded) {
                read_frames(*conn);
            } else {
                read_handshake(*conn);
            }
            // Best-effort write of the just-enqueued 101/control receipt (small
            // packets usually flush in one round, avoiding an extra beat of wait).
            if (!conn->tx.empty()) {
                flush_tx(*conn);
            }
        }
    }

    // Regardless of closing: always best-effort write the residual (the 400 and
    // close receipt are exactly the bytes that must be delivered during a
    // disconnect in flight). Write failure → mark_closed returns idempotently
    // and the remainder is discarded (the peer can no longer read).
    void flush_tx(WsIngressConnection& conn) {
        while (!conn.tx.empty()) {
            const int n = conn.transport->write(conn.tx.data(), conn.tx.size());
            if (n < 0) {
                mark_closed(conn, DisconnectReason::TransportError);
                return;
            }
            if (n == 0) {
                break;  // not writable right now: keep the remainder for the next pump cycle
            }
            conn.tx.erase(conn.tx.begin(), conn.tx.begin() + n);
        }
        // Bounded backlog: a game connection with unwritable bytes past the cap
        // means the peer is not reading — kick it (same as the TCP ingress).
        // In-flight closing receipts are exempt (small bytes, covered by the
        // kStalledTxPumpLimit backstop).
        if (!conn.closing && conn.upgraded && conn.tx.size() > kMaxTxBacklogBytes) {
            glog().warning("ws ingress tx backlog " + std::to_string(conn.tx.size()) +
                           " bytes over cap, kicking slow consumer conn " +
                           std::to_string(conn.id));
            mark_closed(conn, DisconnectReason::SlowConsumer);
        }
    }

    void read_handshake(WsIngressConnection& conn) {
        std::uint8_t buf[4096];
        for (;;) {
            const int n = conn.transport->read(buf, sizeof buf);
            if (n > 0) {
                const auto state = conn.handshake.feed(buf, static_cast<std::size_t>(n));
                if (state == netws::HandshakeParser::State::kNeedMore) {
                    if (static_cast<std::size_t>(n) < sizeof buf) {
                        return;  // buffer not full means all available bytes were consumed: avoid an extra empty read round
                    }
                    continue;
                }
                if (state == netws::HandshakeParser::State::kBad) {
                    // Unparseable request: 400 + disconnect (no upgrade, no event).
                    reject_upgrade(conn, "malformed websocket upgrade request");
                    return;
                }
                // kReady: upgrade criterion + route criterion.
                const auto& request = conn.handshake.request();
                const bool path_ok = request.path == config_.path;
                if (!netws::is_valid_upgrade(request) || !path_ok) {
                    reject_upgrade(conn, path_ok ? "invalid websocket upgrade"
                                                 : "no such route");
                    return;
                }
                const auto accept_reply = netws::make_accept_response(request.key);
                conn.tx.insert(conn.tx.end(), accept_reply.begin(), accept_reply.end());
                conn.upgraded = true;
                ObserverEvent event;
                event.kind = ObserverEvent::Kind::kOpened;
                event.connectionId = conn.id;
                event.endpoint = conn.endpoint;
                events_.push_back(std::move(event));
                // First frame bytes glued to the same chunk as the header are
                // handed to the frame layer (reality of fast clients).
                feed_frame_bytes(conn, conn.handshake.take_remainder());
                return;
            }
            if (n == 0) {
                return;  // no data for now (including an in-progress TLS handshake — WANT_* looks the same)
            }
            // -1: peer close and transport error look the same. A disconnect
            // before upgrade is not reported.
            mark_closed(conn, DisconnectReason::NormalClose, /*emit=*/false);
            return;
        }
    }

    void reject_upgrade(WsIngressConnection& conn, const char* reason) {
        glog().warning("ws upgrade rejected from " + conn.endpoint.address + ":"
                       + std::to_string(conn.endpoint.port) + ": " + reason);
        const auto reply = netws::make_reject_response(reason);
        conn.tx.insert(conn.tx.end(), reply.begin(), reply.end());
        conn.closeReason = DisconnectReason::AdmissionRejected;
        conn.closing = true;   // tear down once the 400 is fully written (io_round closing branch)
        flush_tx(conn);
    }

    void read_frames(WsIngressConnection& conn) {
        std::uint8_t buf[4096];
        for (;;) {
            const int n = conn.transport->read(buf, sizeof buf);
            if (n > 0) {
                feed_frame_bytes(conn, std::span<const std::uint8_t>(buf, static_cast<std::size_t>(n)));
                if (conn.closing) {
                    return;
                }
                if (static_cast<std::size_t>(n) < sizeof buf) {
                    return;
                }
                continue;
            }
            if (n == 0) {
                return;
            }
            mark_closed(conn, DisconnectReason::NormalClose);
            return;
        }
    }

    // ws frame-stream bytes go into the frame parser: game message payload =
    // link Frame byte stream (same parsing face as the TCP ingress), control
    // receipts go into tx, and protocol errors/out-of-contract payloads always
    // disconnect.
    void feed_frame_bytes(WsIngressConnection& conn, std::span<const std::uint8_t> bytes) {
        if (bytes.empty()) {
            return;
        }
        const auto outcome = conn.frames.feed(bytes.data(), bytes.size());
        if (outcome.fatal) {
            mark_closed(conn, DisconnectReason::TransportError);
            return;
        }
        if (!outcome.pending_control.empty()) {
            conn.tx.insert(conn.tx.end(), outcome.pending_control.begin(),
                           outcome.pending_control.end());
        }
        if (outcome.peer_closed) {
            // The close receipt is already in tx (tear down after it is fully
            // written); the session layer receives the same disconnect fact.
            mark_closed(conn, DisconnectReason::NormalClose);
            return;
        }
        for (auto& message : outcome.messages) {
            if (conn.closing) {
                break;
            }
            if (message.opcode != netws::OpCode::kBinary) {
                // The game face uses binary only: text = out-of-contract payload,
                // disconnect rather than silently ignoring it.
                mark_closed(conn, DisconnectReason::TransportError);
                return;
            }
            const auto net_outcome = conn.netframes.feed(message.payload);
            if (net_outcome.fatal) {
                // Corrupt link frame: the frame stream is untrustworthy,
                // disconnect rather than silently skipping it (same discipline
                // as the TCP ingress).
                mark_closed(conn, DisconnectReason::TransportError);
                return;
            }
            for (auto& frame : net_outcome.frames) {
                if (conn.closing) {
                    break;
                }
                if (netlink::is_control(frame)) {
                    // control frames are InterServerLink-only — a client
                    // emitting one is out of contract.
                    mark_closed(conn, DisconnectReason::TransportError);
                    return;
                }
                ObserverEvent event;
                event.kind = ObserverEvent::Kind::kPacket;
                event.connectionId = conn.id;
                event.payload = std::move(frame.payload);
                events_.push_back(std::move(event));
            }
        }
    }

    void reap_closed() {
        for (auto it = connections_.begin(); it != connections_.end();) {
            // Do not tear down while residual bytes are still unwritten (io_round
            // is writing; stalled ones get forcibly torn down by the stalledPumps backstop).
            if (it->second->closing && it->second->tx.empty()) {
                it->second->transport->close();
                it = connections_.erase(it);
            } else {
                ++it;
            }
        }
    }

    // emit=false: disconnect before upgrade (peer slipped away before the
    // handshake) — a socket-level fact, no observer event is produced (Open
    // fires only for upgraded sessions).
    void mark_closed(WsIngressConnection& conn, DisconnectReason reason, bool emit = true) {
        if (conn.closing) {
            return;  // first-cause accounting: never overwrite an existing disconnect reason
        }
        conn.closing = true;
        conn.closeReason = reason;
        if (emit && conn.upgraded) {
            ObserverEvent event;
            event.kind = ObserverEvent::Kind::kClosed;
            event.connectionId = conn.id;
            event.reason = reason;
            events_.push_back(std::move(event));
        }
    }

    void fire_events() {
        std::vector<ObserverEvent> events;
        events.swap(events_);
        for (auto& event : events) {
            if (observer_ == nullptr) {
                break;
            }
            switch (event.kind) {
                case ObserverEvent::Kind::kOpened:
                    observer_->onConnectionOpened(event.connectionId, event.endpoint);
                    break;
                case ObserverEvent::Kind::kPacket:
                    observer_->onPacketReceived(
                        event.connectionId,
                        std::span<const std::uint8_t>(event.payload.data(), event.payload.size()));
                    break;
                case ObserverEvent::Kind::kClosed:
                    observer_->onConnectionClosed(event.connectionId, event.reason);
                    break;
            }
        }
    }

    WsIngressConfig config_;
    netlink::TcpListener tcpListener_;
    apollo::net::tls::TlsListener tlsListener_;
    std::unordered_map<ConnectionID, std::unique_ptr<WsIngressConnection>> connections_;
    std::vector<ObserverEvent> events_;
    std::deque<HandedOp> handoff_;
    std::mutex handoffMutex_;
    ConnectionID nextConnectionId_;
    IClientIngressObserver* observer_{nullptr};
    bool started_{false};
    bool draining_{false};  // pump-thread exclusive (beginDrain is called on the host pump thread)
};

} // namespace

std::unique_ptr<ClientIngressServer> makeWsClientIngressServer(const WsIngressConfig& config) {
    return std::make_unique<WsClientIngressServer>(config);
}

} // namespace gateway

#else // _WIN32

namespace gateway {

std::unique_ptr<ClientIngressServer> makeWsClientIngressServer(const WsIngressConfig& /*config*/) {
    // The link TCP/TLS base stays out of the M1 batch (POSIX only) — Windows
    // falls back to the null stub.
    return makeNullClientIngressServer();
}

} // namespace gateway

#endif // !_WIN32
