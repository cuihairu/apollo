#pragma once

// BattleRuntime: battle runtime (P2-2; improvement-plan scene tree Scene └─
// BattleRuntime └─ ECS placement; testable skeleton for the four
// battle-determinism constraints)
//
// Responsibility boundaries:
// - Lifecycle mirrors P2 exit criterion (1) create→enter→battle→reward→leave, a
//   one-way state machine (Created→Entering→Battling→Rewarding→Finished); illegal
//   transitions are rejected;
// - Single adjudication domain (constraint (1)): tick() is a synchronous pure
//   advance segment — substream derivation, event production, and hash folding all
//   happen on the calling thread; no async result enters adjudication;
// - Iteration order (constraint (3)): the simulation segment (entity on_update)
//   requires no ordering; the settlement segment (event ordering, reward
//   accounting) executes in entity_id/player_id total order;
// - RNG (constraint (4)): no global cursor; any (tick, stream_id) derives an
//   independent substream;
// - reward is one-way (player-object-model §3): BattleRuntime only produces rewards
//   through IRewardSink, holds no Avatar, and reads no player state; Avatar field
//   wiring and real accounting arrive with P2-4.
//
// Replay recomputation: the same quadruple (world_seed + same input sequence + same
// entity topology) must yield the same event stream and the same hash chain —
// test_battle_runtime judges by exactly this.

#include "apollo/base/rng.hpp"
#include "apollo/game/battle/battle_replay.hpp"
#include "apollo/game/battle/battle_system.hpp"

#include <cstdint>
#include <vector>

namespace apollo::game::battle {

// RNG component placement (battle-determinism §8-P1): Pcg32/StreamId/
// derive_substream live in modules/base (consumed by the whole game domain);
// battle takes them directly via apollo::base and holds no reverse dependency.

// Battle phases (mirroring exit criterion (1)'s five segments; the leave segment's
// terminal state is Finished)
enum class BattlePhase : std::uint8_t {
    Created = 0,   // create: built, no players admitted yet
    Entering = 1,  // enter: gathering participating players
    Battling = 2,  // battle: advancing by tick
    Rewarding = 3, // reward: settlement accounting (synchronous instantaneous segment in the skeleton phase; async reward queue comes with P2-4)
    Finished = 4,  // leave: dissolution terminal state
};

// One-way reward accounting outlet: battle only emits, never ingests. The
// implementation side (from P2-4 on) hooks Avatar accounting; in this skeleton
// phase tests use an in-memory sink.
class IRewardSink {
public:
    virtual ~IRewardSink() = default;
    virtual void on_reward(std::uint64_t player_id, std::int64_t score) = 0;
};

// Event kinds (domain-local numbering; semantic mapping grows with the gameplay
// batch; numbering follows the glossary contract)
enum class EventKind : std::uint32_t {
    Miss = 0,   // miss (combat_roll below the threshold)
    Hit = 1,    // hit
    Reward = 2, // reward accounted
};

// One player intent (an element of the input sequence; protocolization comes with
// the P2-3 contract revision — skeleton-phase uint64 encoding)
struct BattleInput {
    std::uint32_t tick = 0;     // tick the intent belongs to
    std::uint64_t player_id = 0;
    std::uint32_t opcode = 0;   // 1 = attack (the only adjudication semantics in the skeleton phase)
};

class BattleRuntime {
public:
    BattleRuntime(std::uint64_t battle_id, std::uint64_t world_seed,
                  IRewardSink* reward_sink = nullptr);

    // —— lifecycle (one-way; illegal transitions return false) ——
    bool enter_player(std::uint64_t player_id); // Created/Entering → Entering
    bool begin();                               // Entering → Battling (requires participants)
    bool tick(std::uint32_t tick_index,
              const std::vector<BattleInput>& inputs = {}); // advance Battling by one step
    bool finish();                              // Battling → Rewarding → Finished

    BattlePhase phase() const { return phase_; }
    std::uint64_t battle_id() const { return battle_id_; }
    std::uint64_t world_seed() const { return world_seed_; }
    std::int64_t last_tick() const { return last_tick_; } // -1 = no tick yet

    // Current hash-chain value (rolling fold at the end of each tick; after
    // Finished it is the whole-battle fingerprint, comparable tick by tick)
    std::uint64_t hash_chain() const { return hash_chain_; }
    const std::vector<BattleEvent>& events() const { return events_; }

    // Deterministic substream (constraint (4)): take per domain, never share across
    // domains; pure-function derivation, rebuildable at any point in time
    apollo::base::Pcg32 substream(std::uint32_t tick, apollo::base::StreamId stream) const {
        return apollo::base::derive_substream(world_seed_, tick, stream);
    }

    // Participating-entity container (simulation-segment drive surface; the entity
    // topology is scene supply outside the quadruple — tests must use the same topology)
    BattleSystem& system() { return system_; }
    const BattleSystem& system() const { return system_; }

    // Participating players (gathered in the enter segment; unsorted — sorting
    // happens in the settlement segment)
    const std::vector<std::uint64_t>& players() const { return players_; }

private:
    void record_event(std::uint32_t tick, std::uint64_t entity_id,
                      EventKind kind, std::int32_t value);
    void fold_tick_events(); // settlement segment: canonical-order sort + hash-chain fold (constraint (3))
    void settle_rewards();   // Rewarding segment: per player_id, in total order, one sink call each

    std::uint64_t battle_id_;
    std::uint64_t world_seed_;
    IRewardSink* reward_sink_; // non-owning observer pointer (one-way outlet)
    BattlePhase phase_ = BattlePhase::Created;
    BattleSystem system_;
    std::vector<std::uint64_t> players_;
    std::vector<BattleEvent> pending_; // events of this tick, not yet settled
    std::vector<BattleEvent> events_;  // whole-battle event stream (canonical order within a tick)
    std::uint64_t hash_chain_ = 0;
    std::int64_t last_tick_ = -1; // strictly-increasing criterion (tick 0 included; no replay)
};

} // namespace apollo::game::battle
