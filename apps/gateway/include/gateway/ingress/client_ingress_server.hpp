#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace gateway {

using ConnectionID = std::uint64_t;

struct ClientEndpoint {
    std::string address;
    std::uint16_t port{0};
};

// Bounded backlog (L51, shared by the TCP/WS client ingress): cap on a single
// connection's residual outbound bytes — an undrained write that also exceeds
// the cap = peer not reading, so kick the line. 2x kMaxPayload: enough to hold
// one max-size payload frame in flight plus one frame of headroom.
inline constexpr std::size_t kMaxTxBacklogBytes = 2 * 1024 * 1024;

// Bounded backlog (L51): cap on op count in the cross-thread handoff queue —
// when the send side produces faster than the pump consumes, drop the oldest
// at the cap (frame numbers are only assigned on the pump drain side, so
// dropping an op opens no sequence gap). Same order of magnitude as the
// admission queue kDefaultCap.
inline constexpr std::size_t kMaxHandoffOps = 1024;

enum class DisconnectReason {
    NormalClose,
    IdleTimeout,
    AdmissionRejected,
    TransportError,
    // Slow-reader kick (L51 bounded-backlog face): outbound backlog over the
    // cap = peer not reading — disconnect to protect memory; the session
    // retention window carries reconnect-resume (non-normal close, session
    // resume semantics same as a transport error).
    SlowConsumer,
};

class IClientIngressObserver {
public:
    virtual ~IClientIngressObserver() = default;

    virtual void onConnectionOpened(ConnectionID connectionId, const ClientEndpoint& endpoint) = 0;
    virtual void onPacketReceived(ConnectionID connectionId, std::span<const std::uint8_t> payload) = 0;
    virtual void onConnectionClosed(ConnectionID connectionId, DisconnectReason reason) = 0;
    virtual void onConnectionIdle(ConnectionID connectionId) = 0;
};

class ClientIngressServer {
public:
    virtual ~ClientIngressServer() = default;

    virtual void start() = 0;
    virtual void stop() = 0;

    // Host-pump driven (same seam discipline as net M1: the mechanism spawns
    // zero internal threads): accept / frame rx / frame tx all advance here.
    // The null stub is a no-op — no transport to pump.
    virtual void pump() {}

    // Actual listening port (a kernel-assigned port 0 is read back here; 0 before start).
    virtual std::uint16_t listenPort() const { return 0; }

    // All listening ports (assembly order; a fan-in returns each sub-ingress,
    // a single ingress returns itself).
    // A kernel-assigned port 0 is read back here; listeners not started yet report 0.
    virtual std::vector<std::uint16_t> listenPorts() const { return {listenPort()}; }

    // Drain face (P4 drain batch): stop accepting new connections (close the
    // listener); existing connections keep being served. Idempotent; the null
    // stub is a no-op.
    virtual void beginDrain() {}

    // Active connection count (drain adjudication face: registered connections not closing).
    virtual std::size_t activeConnections() const { return 0; }

    // Snapshot of registered connection ids (drain forced-close collection face).
    virtual std::vector<ConnectionID> connectionIds() const { return {}; }

    virtual void send(ConnectionID connectionId, std::span<const std::uint8_t> payload) = 0;
    virtual void close(ConnectionID connectionId, DisconnectReason reason) = 0;

    virtual void setObserver(IClientIngressObserver* observer) = 0;
};

std::unique_ptr<ClientIngressServer> makeNullClientIngressServer();

} // namespace gateway
