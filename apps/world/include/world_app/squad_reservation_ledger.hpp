#pragma once

// Squad capacity reservation ledger (D11 issuer=Base batch 2, 04 §4.3
// reservation lifecycle): after Base's stamp, it requests capacity holding the
// roster_hash (974 squad_capacity_request); World books the reservation against
// the cell hosting the target instance and replies 975 grant/rejection code.
// S03 slot semantics anchor (07 §3.1): a capacity slot = report-window
// sampling / heartbeat-window expiry / World admission consumption — in this
// batch the capacity source is injected via CapacityView (active wiring = a
// config-face bridge, with the real self-report swapped in by the S03 landing
// batch); the ledger records only its own holds (reserved, not consumed), and
// effective free = view free − ledger hold.
//
// Lifecycle: request reserves (slots = member count) → grant carries an expiry
// window → member enter consumes credential by credential (each one releases
// one slot; when hold reaches zero the account is closed) → sweep reclaims the
// whole batch on expiry without consumption (design: a reservation already
// expired at issuance is treated as a rejection → validate is the issuers-face
// window check, and an expired window = code 4 back to Base). Rejection codes
// are returned explicitly, never silently degraded: 1=no capacity 2=instance
// unknown 3=draining 4=window passed (used by the issuer face when validate is
// false).
//
// Threading contract: single writer (M1 pump context = gameThread_, same
// bookkeeping discipline as the CellSpaceReport intake point) — no internal
// lock; tests drive it single-threaded.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace world_app {

// 974 squad_capacity_request decode view (field order = messages.xml 974).
struct SquadCapacityRequest {
    std::uint64_t request_id = 0;
    std::uint64_t party_id = 0;
    std::uint64_t instance_id = 0;
    std::uint64_t cell_id = 0;
    std::string roster_hash;
    std::int32_t slots = 0;
};

// Capacity view (injection seam): the capacity bookkeeping fact source is the
// cell self-report face (S03), so the ledger never invents it.
class SquadCapacityView {
public:
    virtual ~SquadCapacityView() = default;
    // Whether the target instance is known (unknown → code 2). cell_id =
    // the 974's owning-cell claim: instances are cell-local authorities
    // (04 §4.3 roster authority stays cell-side — the World's assignment
    // table never sees squad instance ids), so production adjudicates
    // attribution through the owning cell; S03 self-reporting tightens
    // this gate with real per-cell books.
    virtual bool instance_known(std::uint64_t cell_id,
                                std::uint64_t instance_id) const = 0;
    // Whether the target instance is draining (→ code 3): judged via the
    // owning cell's drain/retire state, same attribution as above.
    virtual bool instance_draining(std::uint64_t cell_id,
                                   std::uint64_t instance_id) const = 0;
    // The target cell's currently assignable free slots (raw value without the
    // ledger hold; an insufficient difference → code 1).
    virtual std::int32_t free_slots(std::uint64_t cell_id) const = 0;
};

// 975 squad_capacity_grant reply fields (granted = code == 0).
struct SquadCapacityGrant {
    std::uint64_t request_id = 0;
    bool granted = false;
    std::string reservation_id;   // non-empty when granted
    std::uint64_t expires_at = 0; // when granted = now + window (milliseconds)
    std::int32_t code = 0;        // 0=reserved 1=no capacity 2=instance unknown 3=draining
};

class SquadReservationLedger {
public:
    // The capacity_view lifetime is held by the caller (≥ the ledger's);
    // grant_window_ms = the reservation expiry window (milliseconds, fact
    // source of the 975 expires_at).
    SquadReservationLedger(const SquadCapacityView& capacity_view,
                           std::uint64_t grant_window_ms);

    // Reservation request (974 intake point): slots <= 0 is rejected as no
    // capacity (code 1, nothing booked); when granted, reservation_id is
    // non-empty (minted monotonically by the ledger as "sq-<n>").
    SquadCapacityGrant request(const SquadCapacityRequest& req,
                               std::uint64_t now_ms);

    // Issuer-face window check (batch 3 check before Base issuance; an expired
    // window = code 4 rejection): live = on the books and not expired. Does
    // not consume and does not advance.
    bool validate(const std::string& reservation_id,
                  std::uint64_t now_ms) const;

    // Member-enter credential consumption: each credential releases one slot
    // (hold -1); when hold reaches zero the account is closed.
    // Unknown/expired/already-closed = false (expiry means reclaimed, see
    // sweep_expired).
    bool consume(const std::string& reservation_id, std::uint64_t now_ms);

    // Whole-batch reclaim at expiry (driven by the gameLoop tick): returns the
    // number of reclaimed entries; all holds are released.
    std::size_t sweep_expired(std::uint64_t now_ms);

    // Observation face: ledger hold occupancy (per-cell dimension); live count.
    std::int32_t held_slots(std::uint64_t cell_id) const;
    std::size_t live_count() const { return reservations_.size(); }

    // Reservation snapshot (for observation/test assertions, read in the
    // single-writer context).
    struct Reservation {
        std::string reservation_id;
        std::uint64_t party_id = 0;
        std::uint64_t instance_id = 0;
        std::uint64_t cell_id = 0;
        std::string roster_hash;
        std::int32_t slots = 0;       // original requested slot count
        std::int32_t held = 0;        // unconsumed remaining slots
        std::uint64_t expires_at = 0;
    };
    bool find(const std::string& reservation_id, Reservation& out) const;

private:
    struct Entry {
        Reservation view;
    };

    const SquadCapacityView* view_;
    std::uint64_t grant_window_ms_;
    std::uint64_t next_id_ = 1;
    std::unordered_map<std::string, Entry> reservations_;
    // Per-cell hold totals (a projection of reservations_, O(1) read).
    std::unordered_map<std::uint64_t, std::int32_t> holds_;
};

} // namespace world_app