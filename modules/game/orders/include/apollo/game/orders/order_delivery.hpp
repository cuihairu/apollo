#pragma once

// Delivery driver (todo L63 batch 16) — delivers pending orders to "the
// player's current Base".
//
// Resolution seam (BaseResolver): every tick, every attempt re-resolves the
// player's current owner (address + ownership generation); the driver itself
// caches no Base identity — once a migration/upgrade changes ownership, the
// next attempt delivers to the new home (provable by the resolver_calls counter:
// attempts == resolutions). A nullopt return (player offline / directory not up
// / mid-migration) → this tick suspends and the order stays pending for
// backoff retry, never permanently bound to a Base ID/IP.
//
// Channel seam (DeliveryChannel): true means the business confirmed
// completion (the fulfillment executor has recorded the reward), not "the peer
// received it"; false/exception = not completed this tick, retry with backoff.
//
// Backoff: the first attempt is immediate; after the Nth failure
// next_due = now + initial * 2^(N-1), capped at max_backoff; each tick has a
// budget of max_attempts_per_tick, and pending orders over budget are left for
// the next tick (stable progress by acceptance order; the head is not starved).

#include "apollo/game/orders/order_store.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>

namespace apollo::game::orders {

struct BaseEndpoint {
    std::string address;
    std::uint64_t generation = 0;  // ownership generation (accounting credential for completed delivery)
};

// Resolve a player's current owner: nullopt = no Base at present
// (offline/unreachable/directory missing).
using BaseResolver =
    std::function<std::optional<BaseEndpoint>(std::uint64_t player_id)>;

// Delivery channel: true = business-confirmed completion (not mere receipt).
using DeliveryChannel =
    std::function<bool(const OrderRecord& record, const BaseEndpoint& base)>;

struct DeliveryConfig {
    std::uint64_t initial_backoff_ms = 1000;
    std::uint64_t max_backoff_ms = 60000;
    std::size_t max_attempts_per_tick = 16;
};

class OrderDelivery {
public:
    struct TickStats {
        std::size_t processed{0};  // due orders consumed this tick (within budget)
        std::size_t delivered{0};
        std::size_t deferred{0};   // due but not completed this tick (no Base/rejected/persistent failure)
    };

    OrderDelivery(OrderStore& store, BaseResolver resolver,
                  DeliveryChannel channel,
                  DeliveryConfig config = {});

    // Advance one tick: consume due pending orders (within budget); on success,
    // mark_delivered durably writes the tombstone.
    TickStats tick(std::int64_t now_ms);

    // Backoff duration after the Nth failure (initial * 2^(N-1), capped at max).
    [[nodiscard]] std::uint64_t backoff_for(std::uint64_t failed_attempts) const;

    std::uint32_t attempts(std::uint64_t order_id) const;       // failure count (reset on success)
    const std::string* last_error(std::uint64_t order_id) const;  // reason for the most recent non-completion
    std::uint64_t resolver_calls() const { return resolver_calls_; }

private:
    struct RetryState {
        std::uint32_t attempts{0};
        std::int64_t next_due_ms{0};
        std::string last_error;
    };

    void note_failure(std::uint64_t order_id, std::int64_t now_ms,
                      const char* reason);

    OrderStore& store_;
    BaseResolver resolver_;
    DeliveryChannel channel_;
    DeliveryConfig config_;
    std::map<std::uint64_t, RetryState> retry_;
    std::uint64_t resolver_calls_ = 0;
};

}  // namespace apollo::game::orders
