#include "apollo/game/battle/battle_runtime.hpp"

#include <algorithm>

namespace apollo::game::battle {

// Skeleton-phase adjudication constants: the combat_roll pass threshold and
// damage base (gameplay numbers get tuned by the gameplay batch; semantics
// unchanged — adjudication depends only on the (world_seed, tick, CombatRoll)
// substream, constraint 4)
namespace {
constexpr double kCombatRollThreshold = 0.5;
constexpr std::int32_t kHitDamageBase = 10;
constexpr float kTickDelta = 0.1f; // 10Hz contract (clock-and-time §3)
} // namespace

BattleRuntime::BattleRuntime(std::uint64_t battle_id, std::uint64_t world_seed,
                             IRewardSink* reward_sink)
    : battle_id_(battle_id), world_seed_(world_seed), reward_sink_(reward_sink) {}

bool BattleRuntime::enter_player(std::uint64_t player_id) {
    if (phase_ != BattlePhase::Created && phase_ != BattlePhase::Entering) {
        return false;
    }
    if (player_id == 0) {
        return false;
    }
    const bool dup =
        std::find(players_.begin(), players_.end(), player_id) != players_.end();
    if (dup) {
        return false;
    }
    players_.push_back(player_id);
    phase_ = BattlePhase::Entering;
    return true;
}

bool BattleRuntime::begin() {
    if (phase_ != BattlePhase::Entering || players_.empty()) {
        return false;
    }
    phase_ = BattlePhase::Battling;
    last_tick_ = -1;
    return true;
}

bool BattleRuntime::tick(std::uint32_t tick_index,
                         const std::vector<BattleInput>& inputs) {
    if (phase_ != BattlePhase::Battling) {
        return false;
    }
    // Recomputation-replay contract: ticks strictly increase (tick 0 cannot be
    // replayed either); a skipped or reverted tick mismatches (the premise
    // of battle-determinism §3's per-tick comparison; frame-loss catch-up is
    // the upper-layer scene tick's responsibility, not patched in here)
    if (static_cast<std::int64_t>(tick_index) <= last_tick_) {
        return false;
    }
    last_tick_ = tick_index;

    // —— Simulation stage (constraint 3: no ordering required) ——
    system_.update(kTickDelta);

    // —— Adjudication stage (constraint 1: synchronous; constraint 4: substream derivation) ——
    // Inputs are sorted by (player_id, opcode) first: the arrival order of a
    // same-tick input set must not affect the result.
    auto ordered = inputs;
    std::sort(ordered.begin(), ordered.end(),
              [](const BattleInput& a, const BattleInput& b) {
                  if (a.player_id != b.player_id) return a.player_id < b.player_id;
                  return a.opcode < b.opcode;
              });
    for (const auto& in : ordered) {
        if (in.tick != tick_index) {
            continue; // input intended for another tick: left for its own tick
                      // (outside this tick's adjudication domain)
        }
        if (in.opcode != 1) {
            continue; // only attack semantics in the skeleton phase
        }
        auto rng = substream(tick_index, apollo::base::StreamId::CombatRoll);
        const double roll = rng.next_double();
        if (roll < kCombatRollThreshold) {
            record_event(tick_index, in.player_id, EventKind::Hit,
                         kHitDamageBase + static_cast<std::int32_t>(rng.next_uint32() % 90));
        } else {
            record_event(tick_index, in.player_id, EventKind::Miss, 0);
        }
    }
    fold_tick_events();
    return true;
}

bool BattleRuntime::finish() {
    if (phase_ != BattlePhase::Battling) {
        return false;
    }
    phase_ = BattlePhase::Rewarding;
    settle_rewards();
    fold_tick_events();
    phase_ = BattlePhase::Finished;
    return true;
}

void BattleRuntime::record_event(std::uint32_t tick, std::uint64_t entity_id,
                                 EventKind kind, std::int32_t value) {
    BattleEvent e;
    e.tick = tick;
    e.entity_id = entity_id;
    e.kind = static_cast<std::uint32_t>(kind);
    e.value = value;
    pending_.push_back(e);
}

void BattleRuntime::fold_tick_events() {
    // Settlement stage (constraint 3): this tick's events are sorted into
    // canonical order (entity_id/kind/value) then folded into the chain in one
    // pass — the hash of the whole same-tick event set is independent of
    // generation order.
    std::sort(pending_.begin(), pending_.end(), battle_event_canonical_less);
    for (const auto& e : pending_) {
        hash_chain_ = hash_chain_step(hash_chain_, e);
    }
    events_.insert(events_.end(), pending_.begin(), pending_.end());
    pending_.clear();
}

void BattleRuntime::settle_rewards() {
    // Rewarding stage (same discipline as constraint 3): accounted in full
    // player_id order; reward value = that player's total hit damage (skeleton
    // contract, gameplay numbers follow the gameplay batch).
    auto ordered = players_;
    std::sort(ordered.begin(), ordered.end());
    const std::uint32_t settle_tick =
        last_tick_ < 0 ? 0 : static_cast<std::uint32_t>(last_tick_);
    for (const auto pid : ordered) {
        std::int64_t score = 0;
        for (const auto& e : events_) {
            if (e.entity_id == pid && e.kind == static_cast<std::uint32_t>(EventKind::Hit)) {
                score += e.value;
            }
        }
        record_event(settle_tick, pid, EventKind::Reward, static_cast<std::int32_t>(score));
        if (reward_sink_) {
            reward_sink_->on_reward(pid, score);
        }
    }
}

} // namespace apollo::game::battle
