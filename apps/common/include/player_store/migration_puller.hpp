#pragma once

// Migration snapshot pull client (P0-2 route 2, five-step step ②: new zone → old zone,
// contracts 935/936).
// The dialing base is StoreDial (same directory) — this file carries only the 935/936
// request/reply semantics.

#include "player_store/migration_wire.hpp"
#include "player_store/store_dial.hpp"

#if APOLLO_NET_LINK_HAS_JSON

namespace player_store {
namespace migration {

class MigrationPuller {
public:
    MigrationPuller(const std::string& route_json, const std::string& host,
                    std::uint16_t port)
        : dial_(route_json, "base-migration", "world", host, port) {}

    bool ready() const { return dial_.ready(); }
    bool waitUp() const { return dial_.waitUp(); }
    void shutdown() { dial_.shutdown(); }

    // 935 → 936: snapshot pull (decode/timeout/disconnect all normalize to success=false)
    SnapshotData pull(std::uint64_t player_id, std::uint64_t request_id) {
        SnapshotData out;
        if (!dial_.ready()) {
            out.error_message = "puller not ready";
            return out;
        }
        SnapshotRequest req;
        req.player_id = player_id;
        req.request_id = request_id;
        auto reply = dial_.call(encodeFrame(req));
        if (!reply) {
            out.error_message = "snapshot request timed out";
            return out;
        }
        SnapshotReply msg;
        protocol::SessionID session = 0;
        if (!decodeFrame(*reply, msg, session)) {
            out.error_message = "snapshot reply undecodable";
            return out;
        }
        out.success = msg.success;
        out.error_message = msg.error_message;
        out.profile_json = std::move(msg.profile_json);
        out.session_id = msg.session_id;
        out.gateway_id = msg.gateway_id;
        out.home_zone_id = msg.home_zone_id;
        return out;
    }

private:
    StoreDial dial_;
};

} // namespace migration
} // namespace player_store

#endif // APOLLO_NET_LINK_HAS_JSON
