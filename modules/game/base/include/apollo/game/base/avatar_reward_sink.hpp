#pragma once

#include "apollo/game/battle/battle_runtime.hpp"
#include "apollo/game/base/avatar.hpp"

#include <cstdint>
#include <string_view>

namespace apollo::game::base {

// AvatarRewardSink: real accounting of battle settlement rewards into Avatar
// long-lived state (P2-4 "rewards land one-way on the Avatar" wiring,
// player-object-model §3). The P2-2 skeleton-phase Instance closed loop used the
// test-side MemoryRewardSink; this class is the first production-semantics
// implementation — score accumulates into the Progress "exp" key and calls
// mark_dirty (persisted via SaveQueue/write-behind).
//
// battle only emits, never ingests (the one-way IRewardSink outlet): this sink
// writes back no battle state. Per-player accounting: a score recorded for a
// player_id other than the owner's is ignored (during the skeleton phase the sink
// is bound one-to-one with a single Avatar; multi-player settlement splitting
// expands with the P2 battle settlement surface).
class AvatarRewardSink : public apollo::game::battle::IRewardSink {
public:
    static constexpr std::string_view kExpKey = "exp";

    explicit AvatarRewardSink(Avatar& avatar)
        : avatar_(avatar) {
    }

    void on_reward(std::uint64_t player_id, std::int64_t score) override {
        if (player_id != avatar_.player_id() || score == 0) {
            return;
        }
        avatar_.add_progress(kExpKey, score);
    }

private:
    Avatar& avatar_;
};

} // namespace apollo::game::base
