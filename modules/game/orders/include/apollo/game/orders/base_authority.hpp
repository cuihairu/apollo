#pragma once

// Exclusive Base activation/write-authority registry (todo L64 batch 17) —
// the single authority for "player's current Base + ownership generation".
//
// A player has exactly one authority-holding Base at any instant: activate()
// assigns ownership generations monotonically, and the later arrival replaces
// the earlier one (concurrent login: the new session's Base takes over, and the
// old Base's late write authority is immediately invalid); resolve() is the
// real source for the OrderDelivery::BaseResolver seam (nullopt = offline /
// no owner / mid-migration); release() only succeeds when the generation
// matches the current holder — a late release from a displaced old Base leaves
// the new ownership untouched. Neither activation nor release touches
// PlayerDirectory/session state (an offline activation registers immediately
// and takes effect on registration).
//
// Journal text lines (append-only event order, uniform 5-field format):
//   state|player_id|generation|timestamp_ms|address
//   state ∈ {A=activated, R=released}; the address field is empty on R rows (a
//   release does not point at a Base). Replay rebuilds the current holder and
//   the per-player generation watermark: restarts never rewind generations
//   (an old process cannot obtain an already-issued generation), so ownership
//   generations remain valid validation credentials across interface/storage
//   restarts. Release events never lower the watermark.
//
// Threading model: class-internal mutex (activation side and delivery side are
// both thread-safe); resolve() returns a copy.

#include <cstdint>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <string>

#include "apollo/game/orders/order_delivery.hpp"  // BaseEndpoint

namespace apollo::game::orders {

struct AuthoritySnapshot {
    std::uint64_t generation = 0;  // ownership generation (0 = activation rejected/unknown)
    std::string address;            // authority-holding Base address
    std::int64_t since_ms = 0;      // activation time of this generation
};

class BaseAuthorityRegistry {
public:
    explicit BaseAuthorityRegistry(std::string journal_path);

    // Open/recover: replay to rebuild the current holder and generation watermark;
    // missing/unwritable directory → false.
    bool open();

    // Activate/take over: assign a new generation and displace the existing
    // holder. Empty player/address → empty snapshot (nothing written).
    AuthoritySnapshot activate(std::uint64_t player_id, const std::string& address,
                               std::int64_t now_ms);

    // Current write-authority owner (source for the BaseResolver seam): nullopt =
    // offline / no owner.
    std::optional<BaseEndpoint> resolve(std::uint64_t player_id) const;

    // Release: only when the generation matches the current holder (a late
    // release from a displaced old Base has no effect).
    bool release(std::uint64_t player_id, std::uint64_t generation);

    std::optional<AuthoritySnapshot> holder(std::uint64_t player_id) const;  // observability
    std::size_t holder_count() const;

private:
    std::string render_line(char state, std::uint64_t player_id, std::uint64_t generation,
                            std::int64_t ms, const std::string& address) const;
    bool append_line(const std::string& line);
    bool replay();
    std::uint64_t next_generation(std::uint64_t player_id) const;  // called with the lock held

    mutable std::mutex mutex_;
    std::string journal_path_;
    std::map<std::uint64_t, AuthoritySnapshot> holders_;   // current holders
    std::map<std::uint64_t, std::uint64_t> generation_;   // per-player generation watermark
    std::ofstream out_;
    bool opened_ = false;
};

}  // namespace apollo::game::orders
