#pragma once

// Reliable acceptance and persistent pending list for orders/notifications
// (todo L63 batch 16).
//
// Acceptance-side contract — "acknowledged receipt is not fulfillment
// completed": accept() counts as accepted only after append+flush reaches disk
// successfully (returns accepted, so the caller may then ack "received" to the
// channel); the order stays in pending state until mark_delivered() durably
// writes its tombstone. A crash between the two states is recovered by journal
// replay back to pending (accepted-but-undelivered orders are not lost), and a
// channel resend under the same order id hits the idempotent tombstone instead
// of creating a second order.
//
// Identity contract — "orders are keyed on stable player/character identity":
// an order carries only the channel order id (order_id, idempotency key) + the
// stable player identity (player_id); it never carries or caches any Base
// process identity — resolving the current ownership at delivery time (address
// + ownership generation) lives in OrderDelivery (order_delivery.hpp) and is
// queried fresh each tick (never permanently bound to a Base ID/IP; once a
// migration/upgrade changes ownership, the next tick delivers to the new home).
//
// The journal file is the single source of truth: plain text, one record per
// line (uniform 7-field format):
//   state|order_id|player_id|received_ms|delivered_ms|base_generation|payload
//   state ∈ {P=pending, D=delivered} (P rows carry 0 for
//   delivered_ms/base_generation); a later row for the same order overrides the
//   earlier one (append-only event order). open() replays to rebuild the index,
//   then compacts the snapshot: one line per order via a tmp+rename rewrite (a
//   crash leaves the old file, and the event order remains fully replayable).
// payload must not contain '\n' or '|' (line-format constraint; a channel
// payload must be single-line with no pipe — accept() rejects it explicitly
// rather than silently truncating).
//
// Threading model: class-internal mutex (acceptance side and delivery side are
// both thread-safe); find() returns an internal pointer and assumes reads do
// not run concurrently with writes (same contract as PlayerDirectory::find).

#include <cstdint>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace apollo::game::orders {

struct OrderRecord {
    std::uint64_t order_id = 0;      // channel order id (idempotency key)
    std::uint64_t player_id = 0;     // stable player identity (delivery lookup key)
    std::string payload;             // channel notification payload (fulfillment executor input)
    std::uint64_t receive_seq = 0;   // acceptance sequence (internally monotonic; stable pending order)
    std::int64_t received_ms = 0;
    std::int64_t delivered_ms = 0;   // 0 = delivery not completed
    std::uint64_t delivered_base_generation = 0;  // Base ownership generation when delivery completed

    [[nodiscard]] bool delivered() const noexcept { return delivered_ms != 0; }
};

class OrderStore {
public:
    struct AcceptResult {
        bool accepted{false};   // newly created and persisted this call (caller may ack "received")
        bool duplicate{false};  // idempotent hit on a known order id (channel resend, not an error; no recreate, no progress reset)
    };

    explicit OrderStore(std::string journal_path);

    // Open/recover: if the file exists, replay to rebuild the index + compact
    // the snapshot; missing/unwritable directory → false (surfaced to the
    // caller — the pending list must never be lost silently).
    bool open();

    // Reliable acceptance (idempotency key order_id): accepted only when
    // append+flush succeeds. Order id 0 / player 0 / payload containing '\n' or
    // '|' → {false,false} (line-format / identity-side rejection).
    AcceptResult accept(std::uint64_t order_id, std::uint64_t player_id,
                        const std::string& payload, std::int64_t now_ms);

    // Mark delivered (durable tombstone via append+flush). Unknown order id /
    // already delivered / ownership generation 0 (the resolution seam must
    // supply a valid generation before completion counts) → false. On write
    // failure the in-memory change is rolled back rather than pretending
    // completion (the order stays pending and is retried next tick).
    bool mark_delivered(std::uint64_t order_id, std::uint64_t base_generation,
                        std::int64_t now_ms);

    // Pending snapshot (stable acceptance order; consumption side for the delivery driver).
    std::vector<OrderRecord> pending() const;

    const OrderRecord* find(std::uint64_t order_id) const;
    std::size_t pending_count() const;
    std::size_t delivered_count() const;
    std::size_t total_count() const;

private:
    std::string render_line(const OrderRecord& record) const;
    bool append_line(const std::string& line);
    bool replay();
    void compact_snapshot();

    mutable std::mutex mutex_;
    std::string journal_path_;
    std::map<std::uint64_t, OrderRecord> orders_;  // keyed by order_id
    std::uint64_t next_receive_seq_ = 1;
    std::ofstream out_;  // resident append handle (after open; closed on write failure, reopened next tick to self-heal)
    bool opened_ = false;
};

}  // namespace apollo::game::orders
