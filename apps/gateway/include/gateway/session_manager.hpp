#pragma once

#include "gateway/ingress/client_ingress_server.hpp"

#include <cstdint>
#include <string>
#include <memory>
#include <unordered_map>
#include <mutex>
#include <atomic>
#include <vector>

namespace gateway {

using SessionID = uint64_t;
using PlayerID = uint64_t;

struct RouteSnapshot {
    uint32_t worldId = 0;
    uint64_t mapId = 0;
    uint64_t instanceId = 0;
    uint64_t spaceId = 0;
    uint64_t routeVersion = 0;
    // L117 split version domains: topology version and route version live in
    // separate domains (D07 -- layout evolution must not push the route
    // watermark).
    uint64_t topologyVersion = 0;
    // L116 first typed-field slice: domain mapping carried back by 918 (same
    // origin as WorldAssignment/SessionBinding) -- executing process,
    // simulation epoch, session binding generation.
    uint64_t cellId = 0;
    uint64_t simulationEpoch = 0;
    uint64_t sessionVersion = 0;
    // L118 ownership domain: data write-authority generation (carried back as
    // 918 write_gen; 0 = undeclared). Kept separate from simulationEpoch
    // (simulation domain) -- the ownership generation is not overwritten by
    // simulation-domain wiring.
    uint64_t writeGen = 0;
    // L122 gateway direct-endpoint discovery plane: the owning cell's M1
    // listen endpoint (carried back as 918 cell_host/cell_port; source =
    // 968 projection <- 960 self-report). Empty host/0 = undeclared --
    // simulation input is relayed through the World manager (existing fallback
    // plane); when present, egress connects directly to the owning cell.
    std::string cellHost;
    uint16_t cellPort = 0;
    // L122 base business direct-endpoint discovery plane: the owning Base's M1
    // listen endpoint (carried back as 918 base_host/base_port; source =
    // 915 landing point <- the Base endpoint actually dialed at login).
    // Empty host/0 = undeclared -- base business goes over the static link via
    // the activation plane (existing fallback plane); when present, connect
    // directly to the owning Base.
    std::string baseHost;
    uint16_t basePort = 0;
    std::string worldServerUrl;

    [[nodiscard]] bool isAssigned() const {
        return !worldServerUrl.empty() || worldId != 0 || instanceId != 0 || spaceId != 0;
    }
};

// Session state
enum class SessionState {
    CONNECTING,     // connecting
    AUTHENTICATED,  // authenticated
    IN_GAME,        // in game
    DISCONNECTING,  // disconnecting
    DISCONNECTED    // disconnected
};

// Client connection info
struct ClientConnection {
    ConnectionID connectionId{0};
    SessionID sessionId;
    PlayerID playerId;
    std::string clientIP;
    uint16_t clientPort;
    SessionState state;
    int64_t lastHeartbeatMs;

    // Session continuity (L53 reconnect): start clock of the retained
    // disconnected state (steady-clock ms; 0 = online). The DISCONNECTED state
    // is ruled by the retention window (checkRetentions) and is exempt from the
    // heartbeat timeout (checkTimeouts skips it).
    int64_t disconnectedAtMs{0};

    // Uplink duplicate/out-of-order rule (L51): the highest frame sequence
    // watermark already accepted for this session (0 = no sequence seen yet).
    // Only acceptUplinkSequence advances it under the manager lock; it survives
    // with the retention window -- after reconnect, replays of old sequences hit
    // the same gate.
    uint64_t uplinkSeqWatermark{0};

    // Session binding generation (L116 session_version source): the number of
    // 913 binds issued for this session (+1 on each rebind of a retained
    // session). Only nextBindGeneration issues numbers, under the manager lock.
    uint64_t bindGeneration{0};

    RouteSnapshot routeSnapshot;
};

// Session manager
class SessionManager {
public:
    // gateway_id = this process's identity (0 = unconfigured / single gateway,
    // numbering starts at 1; when nonzero, session ids carry the gateway
    // identity domain -- unique across gateways coexisting on one plane, and the
    // World session table resolves on a single key).
    explicit SessionManager(std::uint32_t gateway_id = 0);
    ~SessionManager() = default;

    // Create a new session
    SessionID createSession(const std::string& clientIP, uint16_t clientPort, ConnectionID connectionId = 0);

    // Look up a session
    std::shared_ptr<ClientConnection> getSession(SessionID sessionId);

    // Remove a session
    void removeSession(SessionID sessionId);

    // Bind a player
    void bindPlayer(SessionID sessionId, PlayerID playerId);
    void bindConnection(SessionID sessionId, ConnectionID connectionId);

    // Set session state
    void setState(SessionID sessionId, SessionState state);

    // Update heartbeat
    void updateHeartbeat(SessionID sessionId);

    // Uplink duplicate/out-of-order rule (L51): the frame sequence gate --
    // sequence 0 = no-sequence semantics (placeholder header), passes straight
    // through without advancing the watermark; sequence <= watermark = replay /
    // duplicate, rejected (counter +1, returns false); sequence > watermark =
    // accepted and watermark advanced (gaps are treated under stream-transport
    // semantics as dropped-frame holes, tolerated without stalling the chain).
    // The watermark survives with the session's retention window -- after
    // reconnect, replays of old sequences hit the same gate.
    bool acceptUplinkSequence(SessionID sessionId, uint64_t sequence);
    // Session binding generation issue (L116): ++bindGeneration under the
    // manager lock and return it; returns 0 for an unknown session (the binding
    // plane only issues numbers for registered sessions).
    uint64_t nextBindGeneration(SessionID sessionId);

    // Cumulative uplink duplicate rejections (observability/test plane; stable
    // for the lifetime of the manager).
    uint64_t duplicateUplinkFrames() const;

    void assignRoute(SessionID sessionId, const RouteSnapshot& routeSnapshot);
    void clearRoute(SessionID sessionId);
    std::shared_ptr<ClientConnection> bindPlayerAndRoute(
        SessionID sessionId,
        PlayerID playerId,
        const RouteSnapshot& routeSnapshot
    );

    // Session continuity (L53 reconnect): a dropped connection moves to the
    // retained state -- state DISCONNECTED, record the retention window start
    // clock, unbind the connection (no live transport to deliver to).
    // false = not retained (session missing / no player bound / already
    // retained) -> caller proceeds with immediate destruction.
    bool markDisconnected(SessionID sessionId);

    // In-window recovery: rebind the new connection, restore the pre-drop
    // gameplay state (route assigned = IN_GAME, else AUTHENTICATED), reset the
    // heartbeat. false = not retained / window expired / session missing.
    bool resumeSession(SessionID sessionId, ConnectionID connectionId,
                       std::int64_t retentionMs);

    // Get all sessions
    std::vector<std::shared_ptr<ClientConnection>> getAllSessions();

    // Get session count
    size_t getSessionCount() const;

    // Sweep for timed-out sessions (heartbeat-timeout ruling for online
    // sessions; DISCONNECTED retained sessions are not covered here --
    // checkRetentions rules them separately by retention window)
    std::vector<SessionID> checkTimeouts(int timeoutMs);

    // Set of sessions whose retention window expired (DISCONNECTED and dropped
    // longer than the window; the caller destroys them and delivers a deferred
    // disconnect notice). retentionMs <= 0 = no window (returns empty).
    std::vector<SessionID> checkRetentions(std::int64_t retentionMs);

    // Whether a session exists
    bool hasSession(SessionID sessionId) const;

private:
    int64_t getCurrentTimeMs() const;

    mutable std::mutex mutex_;
    std::unordered_map<SessionID, std::shared_ptr<ClientConnection>> sessions_;
    std::atomic<uint64_t> nextSessionId_{1};  // base follows the gateway_id domain (set in the ctor)
    std::atomic<uint64_t> duplicateUplinkFrames_{0};
};

} // namespace gateway
