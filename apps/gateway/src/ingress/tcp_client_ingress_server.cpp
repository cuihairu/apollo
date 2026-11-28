#include "gateway/ingress/tcp_client_ingress_server.hpp"

#if !defined(_WIN32)

#include "apollo/core/log/log_manager.h"
#include "apollo/net/link/frame.hpp"
#include "apollo/net/link/tcp_transport.hpp"

#include <algorithm>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gateway {

namespace netlink = apollo::net::link;

namespace {

apollo::core::log::Logger& glog() {
    return *apollo::core::log::global_log_manager().createLogger("gateway_ingress");
}

// Cross-thread handoff surface: send/close enqueue from any thread, the pump
// thread dequeues and lands them on the socket.
struct HandedOp {
    ConnectionID connectionId{0};
    bool isClose{false};
    DisconnectReason closeReason{DisconnectReason::TransportError};
    std::vector<std::uint8_t> payload;
};

// Observer events: the pump thread buffers them and fires them after the
// work — observer callbacks may re-enter send/close, so they must not fire
// synchronously while walking the connection table.
struct ObserverEvent {
    enum class Kind { kOpened, kPacket, kClosed };

    Kind kind{Kind::kClosed};
    ConnectionID connectionId{0};
    ClientEndpoint endpoint;
    DisconnectReason reason{DisconnectReason::TransportError};
    std::vector<std::uint8_t> payload;
};

struct IngressConnection {
    ConnectionID id{0};
    ClientEndpoint endpoint;
    std::unique_ptr<netlink::ILinkTransport> transport;
    netlink::FrameParser parser;
    std::vector<std::uint8_t> tx;  // outbound remainder (short-write leftover), pump-thread exclusive
    std::uint32_t nextSeq{1};      // no dedup semantics on the ingress side, just fills the slot by frame format
    bool closing{false};
    DisconnectReason closeReason{DisconnectReason::TransportError};
};

class TcpClientIngressServer final : public ClientIngressServer {
public:
    TcpClientIngressServer(std::string host, std::uint16_t port, std::size_t maxConnections,
                           std::uint64_t connectionIdBase)
        : host_(std::move(host)), port_(port), maxConnections_(maxConnections),
          nextConnectionId_(connectionIdBase + 1) {}

    void start() override {
        if (!listener_.start(host_, port_)) {
            throw std::runtime_error("Failed to bind client ingress on "
                                     + host_ + ":" + std::to_string(port_));
        }
        started_ = true;
        glog().info("client ingress listening on " + host_ + ":"
                    + std::to_string(listener_.port()));
    }

    void stop() override {
        // Precondition: the host stops driving the pump thread before calling
        // stop (GatewayServer::stop joins the pump thread first) — the
        // connection table is pump-thread exclusive; tearing it down
        // concurrently from other threads is out of contract.
        if (!started_) {
            return;
        }
        listener_.close();
        for (auto& [id, conn] : connections_) {
            conn->transport->close();
            ObserverEvent event;
            event.kind = ObserverEvent::Kind::kClosed;
            event.connectionId = id;
            event.reason = DisconnectReason::NormalClose;
            events_.push_back(std::move(event));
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
        return started_ ? listener_.port() : 0;
    }

    // Drain surface (P4 drain batch): closing the listener = the kernel
    // rejects new connections (backlog all RST); existing connections keep
    // running io_round as usual. Idempotent — re-entry while draining does
    // not touch the listener again.
    void beginDrain() override {
        if (!started_ || draining_) {
            return;
        }
        draining_ = true;
        listener_.close();
        glog().info("client ingress drain begun: listener closed, " +
                    std::to_string(activeConnections()) +
                    " existing connections served");
    }

    std::size_t activeConnections() const override {
        std::size_t n = 0;
        for (const auto& [id, conn] : connections_) {
            if (!conn->closing) {
                ++n;
            }
        }
        return n;
    }

    std::vector<ConnectionID> connectionIds() const override {
        std::vector<ConnectionID> ids;
        ids.reserve(connections_.size());
        for (const auto& [id, conn] : connections_) {
            if (!conn->closing) {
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
        // Bounded backlog: when the handoff surface is at its cap, drop the
        // oldest (send producing faster than the pump consumes = the pump is
        // stopped or a slow reader is in flight, so stale state is voided
        // first; one warning line per overflow, recovery comes from the
        // pump's natural draining).
        while (handoff_.size() > kMaxHandoffOps) {
            handoff_.pop_front();
            glog().warning("client ingress handoff at cap, dropping oldest queued op");
        }
    }

    void close(ConnectionID connectionId, DisconnectReason reason) override {
        std::lock_guard<std::mutex> lock(handoffMutex_);
        handoff_.push_back(HandedOp{connectionId, true, reason, {}});
    }

    void setObserver(IClientIngressObserver* observer) override { observer_ = observer; }

private:
    void drain_handoff() {
        std::deque<HandedOp> ops;
        {
            std::lock_guard<std::mutex> lock(handoffMutex_);
            ops.swap(handoff_);
        }
        for (auto& op : ops) {
            const auto it = connections_.find(op.connectionId);
            if (it == connections_.end() || it->second->closing) {
                continue;  // late op: drop on arrival when the connection is gone (session race tolerance)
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
            netlink::append_frame(conn.tx, conn.nextSeq++, 0, op.payload);
            flush_tx(conn);
        }
    }

    void accept_new() {
        if (draining_) {
            return;  // no new connections while draining (listener is closed; guard backstops a racing late inbound batch)
        }
        while (auto transport = listener_.accept()) {
            if (maxConnections_ != 0 && connections_.size() >= maxConnections_) {
                glog().warning("client ingress at capacity, dropping incoming connection");
                transport->close();
                continue;
            }
            auto conn = std::make_unique<IngressConnection>();
            conn->id = nextConnectionId_++;
            conn->endpoint = ClientEndpoint{transport->peerAddress(), transport->peerPort()};
            conn->transport = std::move(transport);
            ObserverEvent event;
            event.kind = ObserverEvent::Kind::kOpened;
            event.connectionId = conn->id;
            event.endpoint = conn->endpoint;
            events_.push_back(std::move(event));
            connections_.emplace(conn->id, std::move(conn));
        }
    }

    void io_round() {
        for (auto& [id, conn] : connections_) {
            if (conn->closing) {
                continue;
            }
            flush_tx(*conn);
            if (!conn->closing) {
                read_frames(*conn);
            }
        }
    }

    void flush_tx(IngressConnection& conn) {
        while (!conn.tx.empty() && !conn.closing) {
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
        // Bounded backlog: can't flush and over the cap = the peer isn't
        // reading — kick the line (SlowConsumer; the session retention window
        // carries the reconnect resume). A closing in-flight final ack is
        // exempt (small, handled by the existing pump-stop backstop — this
        // connection has already set closing via mark_closed).
        if (!conn.closing && conn.tx.size() > kMaxTxBacklogBytes) {
            glog().warning("client ingress tx backlog " + std::to_string(conn.tx.size()) +
                           " bytes over cap, kicking slow consumer conn " +
                           std::to_string(conn.id));
            mark_closed(conn, DisconnectReason::SlowConsumer);
        }
    }

    void read_frames(IngressConnection& conn) {
        std::uint8_t buf[4096];
        for (;;) {
            const int n = conn.transport->read(buf, sizeof buf);
            if (n > 0) {
                const auto outcome = conn.parser.feed(buf, static_cast<std::size_t>(n));
                if (outcome.fatal) {
                    // Framing corrupted (len over the cap / tail checksum
                    // fails): the frame stream is no longer trustworthy, so
                    // disconnect rather than silently skipping (frame.hpp
                    // tolerant-framing discipline).
                    mark_closed(conn, DisconnectReason::TransportError);
                    return;
                }
                for (auto& frame : outcome.frames) {
                    if (conn.closing) {
                        break;
                    }
                    if (netlink::is_control(frame)) {
                        // control frames are InterServerLink-only — a client
                        // sending one is an out-of-contract message, so
                        // disconnect (out-of-contract messages are not
                        // tolerated).
                        mark_closed(conn, DisconnectReason::TransportError);
                        return;
                    }
                    ObserverEvent event;
                    event.kind = ObserverEvent::Kind::kPacket;
                    event.connectionId = conn.id;
                    event.payload = std::move(frame.payload);
                    events_.push_back(std::move(event));
                }
                if (conn.closing) {
                    return;
                }
                if (static_cast<std::size_t>(n) < sizeof buf) {
                    return;  // buffer drained before full: skip one extra empty read round
                }
                continue;
            }
            if (n == 0) {
                return;  // no data available
            }
            // -1: peer close and transport error look identical (seam
            // semantics) — account it as peer close; the session layer
            // receives the same disconnect fact either way.
            mark_closed(conn, DisconnectReason::NormalClose);
            return;
        }
    }

    void reap_closed() {
        for (auto it = connections_.begin(); it != connections_.end();) {
            if (it->second->closing) {
                it->second->transport->close();
                it = connections_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void mark_closed(IngressConnection& conn, DisconnectReason reason) {
        if (conn.closing) {
            return;  // first-cause accounting: never overwrite an existing disconnect reason
        }
        conn.closing = true;
        conn.closeReason = reason;
        ObserverEvent event;
        event.kind = ObserverEvent::Kind::kClosed;
        event.connectionId = conn.id;
        event.reason = reason;
        events_.push_back(std::move(event));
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

    std::string host_;
    std::uint16_t port_{0};
    std::size_t maxConnections_{0};
    netlink::TcpListener listener_;
    std::unordered_map<ConnectionID, std::unique_ptr<IngressConnection>> connections_;
    std::vector<ObserverEvent> events_;
    std::deque<HandedOp> handoff_;
    std::mutex handoffMutex_;
    ConnectionID nextConnectionId_{1};
    IClientIngressObserver* observer_{nullptr};
    bool started_{false};
    bool draining_{false};  // pump-thread exclusive (beginDrain is called on the host pump thread)
};

} // namespace

std::unique_ptr<ClientIngressServer> makeTcpClientIngressServer(
    std::string host, std::uint16_t port, std::size_t maxConnections,
    std::uint64_t connectionIdBase) {
    return std::make_unique<TcpClientIngressServer>(std::move(host), port, maxConnections,
                                                     connectionIdBase);
}

} // namespace gateway

#else // _WIN32

namespace gateway {

std::unique_ptr<ClientIngressServer> makeTcpClientIngressServer(
    std::string /*host*/, std::uint16_t /*port*/, std::size_t /*maxConnections*/,
    std::uint64_t /*connectionIdBase*/) {
    // The link TCP base is not part of the M1 batch (POSIX only) — Windows falls back to the null stub.
    return makeNullClientIngressServer();
}

} // namespace gateway

#endif // !_WIN32
