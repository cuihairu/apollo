#pragma once

// Order fulfillment transaction (todo L64 batch 17) — order validation plus
// atomic durable commit of the reward and its deduplication credential.
//
// Division of labor with OrderStore: OrderStore keeps the channel receipt
// ledger for "accepted → delivered" (acknowledged receipt ≠ fulfillment
// complete); this class keeps the deduplication-credential ledger for
// "fulfillment completed", and the credential journal is the single source of
// truth for reward accounting — fulfillment counts as complete only after
// append+flush succeeds, and a credential hit short-circuits idempotently (no
// second grant, no second accounting entry). Channel resends, lost receipts,
// and driver redelivery (re-delivery after a mark_delivered disk-write failure)
// all converge here on "one fulfillment". The current DB_LOAD/DB_SAVE prototype
// does not provide credential atomicity (a crash between writing the profile
// and recording the credential, no idempotency anchor), so it cannot replace
// this domain.
//
// Atomicity contract: credential append (write-ahead) and reward apply share
// one critical section — append the credential first, then apply; a crash
// between the two is repaired by open()'s replay re-applying each entry (apply
// uses the credential as its idempotency anchor and is re-entrant). If apply
// throws: the credential is kept (the accounting entry stands), the result
// reports granted=false (never claims completion falsely), and on redelivery,
// a credential hit with no apply recorded → one compensatory grant (at most
// one per order within this process; no further apply after success).
//
// Validation side (order validation + exclusive Base write authority):
//  1. the order must have been accepted by OrderStore (an unaccepted order id
//     is rejected — forged orders never grant rewards);
//  2. payload line-format is double-checked (accept already guarantees it, but
//     we re-validate);
//  3. write authority: the current owner from authority_view(order's player)
//     must match the delivery endpoint in both address and generation (a late
//     fulfillment from the old Base after migration/concurrent login is
//     rejected); no owner (offline/directory missing) is rejected.
//
// Credential journal text lines (append-only event order, 5 fields):
//   order_id|player_id|base_generation|fulfilled_ms|payload
// Replay rebuilds the credential index and re-applies rewards; the credential
// ledger carries its own minimal replay payload (independent of OrderStore).
//
// Threading model: class-internal mutex; never holds the OrderStore lock
// nested (released as soon as find() returns).

#include <cstdint>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>

#include "apollo/game/orders/order_delivery.hpp"  // BaseEndpoint, BaseResolver
#include "apollo/game/orders/order_store.hpp"     // OrderRecord

namespace apollo::game::orders {

class OrderFulfillment {
public:
    struct Result {
        bool granted{false};    // success that may be reported back (new grant or idempotent hit)
        bool duplicate{false};  // idempotent hit: fulfilled earlier, nothing granted again
        bool rejected{false};   // rejected by validation/commit
        std::string reason;     // rejection reason (observability)
    };

    // Reward-apply executor (business callback): the credential is its
    // idempotency anchor, re-entrant (same function during open() replay).
    using RewardApply = std::function<void(const OrderRecord&)>;

    OrderFulfillment(OrderStore& store, std::string credential_journal_path,
                     BaseResolver authority_view);

    // Open/recover: replay the credential journal, rebuild the index and re-apply
    // each entry (covering the crash window). An empty apply → replay only
    // rebuilds the index (no reward re-application).
    bool open(RewardApply apply);

    // Fulfill one order: validate → credential idempotency → atomic commit
    // (apply after append).
    Result fulfill(std::uint64_t order_id, const BaseEndpoint& via, std::int64_t now_ms);

    bool has_credential(std::uint64_t order_id) const;
    std::size_t credential_count() const;
    std::size_t replay_apply_failures() const;  // count of apply exceptions during replay (observability)

private:
    struct CredentialRecord {
        std::uint64_t order_id = 0;
        std::uint64_t player_id = 0;
        std::uint64_t base_generation = 0;
        std::int64_t fulfilled_ms = 0;
        std::string payload;
    };

    static OrderRecord to_record(const CredentialRecord& credential);
    std::string render_line(const CredentialRecord& credential) const;
    bool append_line(const std::string& line);
    bool replay(RewardApply& apply);

    OrderStore& store_;
    BaseResolver authority_view_;
    std::string journal_path_;
    RewardApply apply_;
    mutable std::mutex mutex_;
    std::map<std::uint64_t, CredentialRecord> credentials_;
    std::set<std::uint64_t> applied_;  // order ids whose apply succeeded in this process
    std::ofstream out_;
    bool opened_ = false;
    std::size_t replay_apply_failures_ = 0;
};

}  // namespace apollo::game::orders
