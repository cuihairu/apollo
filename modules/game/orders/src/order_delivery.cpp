#include "apollo/game/orders/order_delivery.hpp"

#include <algorithm>

namespace apollo::game::orders {

OrderDelivery::OrderDelivery(OrderStore& store, BaseResolver resolver,
                             DeliveryChannel channel, DeliveryConfig config)
    : store_(store),
      resolver_(std::move(resolver)),
      channel_(std::move(channel)),
      config_(config) {}

OrderDelivery::TickStats OrderDelivery::tick(std::int64_t now_ms) {
    TickStats stats;
    for (const OrderRecord& record : store_.pending()) {
        if (stats.processed >= config_.max_attempts_per_tick) {
            break;  // budget exhausted: remaining orders stay pending, next tick continues in
                    // acceptance order
        }
        const auto rit = retry_.find(record.order_id);
        if (rit != retry_.end() && now_ms < rit->second.next_due_ms) {
            continue;  // backoff not yet due
        }
        ++stats.processed;
        ++resolver_calls_;  // resolve on every attempt: direct evidence that the Base identity is not cached
        std::optional<BaseEndpoint> base;
        if (resolver_) {
            base = resolver_(record.player_id);
        }
        if (!base || base->generation == 0 || base->address.empty()) {
            note_failure(record.order_id, now_ms, "no current base");
            ++stats.deferred;
            continue;
        }
        bool completed = false;
        if (channel_) {
            try {
                completed = channel_(record, *base);
            } catch (...) {
                completed = false;  // channel exception counts as not completed, the chain stays intact
            }
        }
        if (!completed) {
            note_failure(record.order_id, now_ms, "channel not confirmed");
            ++stats.deferred;
            continue;
        }
        // The business side has confirmed; if persisting the tombstone fails, do not claim completion --
        // remain pending for a next-tick resend (the executor will receive a duplicate delivery,
        // dedup belongs to the L64 order transaction domain, this layer does not lie about it).
        if (store_.mark_delivered(record.order_id, base->generation, now_ms)) {
            retry_.erase(record.order_id);
            ++stats.delivered;
        } else {
            note_failure(record.order_id, now_ms, "delivery ack not durable");
            ++stats.deferred;
        }
    }
    return stats;
}

std::uint64_t OrderDelivery::backoff_for(std::uint64_t failed_attempts) const {
    // Doubling growth (stop at the cap, guarding against shift overflow).
    std::uint64_t value = config_.initial_backoff_ms;
    for (std::uint64_t i = 1; i < failed_attempts && value < config_.max_backoff_ms;
         ++i) {
        value *= 2;
    }
    return std::min(value, config_.max_backoff_ms);
}

void OrderDelivery::note_failure(std::uint64_t order_id, std::int64_t now_ms,
                                 const char* reason) {
    RetryState& state = retry_[order_id];
    state.attempts += 1;
    state.next_due_ms =
        now_ms + static_cast<std::int64_t>(backoff_for(state.attempts));
    state.last_error = reason;
}

std::uint32_t OrderDelivery::attempts(std::uint64_t order_id) const {
    const auto it = retry_.find(order_id);
    return it == retry_.end() ? 0 : it->second.attempts;
}

const std::string* OrderDelivery::last_error(std::uint64_t order_id) const {
    const auto it = retry_.find(order_id);
    return it == retry_.end() ? nullptr : &it->second.last_error;
}

}  // namespace apollo::game::orders
