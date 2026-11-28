#pragma once

// Base→World M1 squad-admission link client (D11 issuer=Base slice batch ①,
// contract 972-976): Base actively dials the World management face
// (m1_link_server self_name "world", same dial wiring as
// cell_register_client), carrying the two-way round trip of the
// "acceptor-face proxy application" path — inbound 972
// squad_validation_request (World forwards the cell acceptance request) and
// 975 squad_capacity_grant (World reservation verdict receipt); outbound
// 973 squad_validation_reply (eligibility stamp receipt), 974
// squad_capacity_request (capacity reservation request), 976
// squad_credential_bundle (per-member credential push-down, the 967
// one-frame-per-entry convention).
//
// Same-seam discipline as m1_service_register_client: host-pump-driven,
// zero internal threads — pump() is called from the host's tick hook;
// the thread contract = start/stop/pump belong to the host's single thread,
// state() is any-thread (the counter ledger is mutex-guarded, never held
// across manager_ pump() — inbound handlers callback synchronously inside
// pump, so a host callback may call send_* directly (same pump context) but
// must not re-enter pump()).
//
// This batch (batch ①) lands only the link and wire face (dormant): with
// config missing, assembly does not dial; the production behavior switch
// (acceptor face self-issuing → proxy application) arrives with batch ④
// behind a flag gate. Verdicts belong only to the host: this class is a
// dumb pipe — inbound decode-and-callback, outbound encode-and-send, no
// ledger, no retry, no re-adjudication (retry/timeout semantics take shape
// with batch ②'s World reservation face).
//
// The POSIX real implementation / Windows null stub is closed out by the
// factory (start false = never dials); the consumer face stays free of #if.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace base {

// Inbound 972 (field order fully aligned with messages.xml).
struct SquadValidationRequest {
    std::uint64_t request_id = 0;  // acceptor-side correlation key
    std::uint64_t party_id = 0;
    std::uint64_t instance_id = 0;
    std::uint64_t cell_id = 0;
    std::string members;  // roster snapshot (comma-separated player_id verbatim; splitting belongs to the host)
};

// Inbound 975.
struct SquadCapacityGrant {
    std::uint64_t request_id = 0;
    bool granted = false;
    std::uint64_t reservation_id = 0;  // valid when granted=1
    std::uint64_t expires_at = 0;      // reservation expiry (ms; 0 = no window)
    std::int32_t code = 0;             // 0=reserved; 1=no capacity; 2=instance unknown; 3=draining; 4=window elapsed
};

// Link ledger snapshot (written in pump context, read cross-thread by the
// host/tests — mutex-guarded). Counters are cumulative (they do not reset to
// zero on peer absence), for observation and test assertions.
struct WorldSquadLinkState {
    std::uint64_t validation_requests_in = 0;   // received 972
    std::uint64_t validation_replies_out = 0;   // sent 973
    std::uint64_t capacity_requests_out = 0;    // sent 974
    std::uint64_t capacity_grants_in = 0;       // received 975
    std::uint64_t credentials_out = 0;          // sent 976 (counted per member frame)
    std::uint64_t bad_frames_in = 0;            // frames that failed decode (no callback)
};

class WorldSquadClient {
public:
    virtual ~WorldSquadClient() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;

    // Host pump: link advance + inbound dispatch (handlers callback
    // synchronously within this call).
    virtual void pump(std::uint64_t now_ms) = 0;

    virtual bool linkUp() const = 0;
    virtual WorldSquadLinkState state() const = 0;

    // Inbound callbacks (invoked synchronously in pump context; empty =
    // frames are counted but never forwarded). Inside a host callback, the
    // matching send_* may be called directly (same pump context; see the
    // thread contract).
    virtual void set_validation_handler(
        std::function<void(const SquadValidationRequest&)> fn) = 0;
    virtual void set_grant_handler(
        std::function<void(const SquadCapacityGrant&)> fn) = 0;

    // Outbound 973: eligibility stamp receipt (field order matches the 973
    // definition). Link not up = refuse to send (returns false; retrying is
    // the host's decision — the dumb pipe never auto-retries).
    virtual bool send_validation_reply(std::uint64_t request_id, bool accepted,
                                       const std::string& roster_hash,
                                       const std::string& failed_members,
                                       std::int32_t code) = 0;
    // Outbound 974: capacity reservation request.
    virtual bool send_capacity_request(std::uint64_t request_id,
                                       std::uint64_t party_id,
                                       std::uint64_t instance_id,
                                       std::uint64_t cell_id,
                                       const std::string& roster_hash,
                                       std::int32_t slots) = 0;
    // Outbound 976: per-member credential frame.
    virtual bool send_credential_bundle(
        std::uint64_t request_id, std::uint64_t reservation_id,
        std::uint64_t credential_id, std::uint64_t player_id,
        std::uint64_t squad_id, std::uint64_t instance_id,
        std::uint64_t cell_id, const std::string& roster_hash,
        std::uint64_t issued_at, std::uint64_t expires_at,
        const std::string& issuer) = 0;
};

struct WorldSquadClientConfig {
    // World M1 management face address; empty host / port 0 = never dial
    // (the default unwired form).
    std::string world_host;
    std::uint16_t world_port = 0;
    // This Base's zone id (for the observation face; 0 = assembly fails
    // visibly — never dial an identity-less link).
    std::uint64_t base_id = 0;
    // Contract route-table JSON (empty path = assembly fails visibly, no
    // implicit fallback).
    std::string route_json;
    // Link self-name (the peer's routing key; empty = self-minted
    // "base-squad-<base_id>").
    std::string self_name;
};

// Factory: POSIX real implementation / Windows null stub (start false =
// never dials).
std::unique_ptr<WorldSquadClient> makeWorldSquadClient(
    WorldSquadClientConfig config);

} // namespace base
