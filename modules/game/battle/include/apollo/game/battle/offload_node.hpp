#pragma once

// InstanceOffloadNode: skeleton on the battle-instance process side (P3-1 batch 2;
// term-contract §1.3 battle-instance process row: one process per scene — this node
// carries exactly one instance at a time).
//
// Responsibilities (§3 BattleInstance Manager counterpart, skeleton contract):
//   - spawn_request intake: ack-on-accept receipt (ADR-017; always accepted during
//     the skeleton phase — the full/template-unregistered rejection surface comes
//     with the machined control-plane batch);
//   - BattleRuntime driving: inputs queue on the instance tick axis, advanced by
//     tick(); participating players enter lazily at first sight of input (gathered
//     in the enter segment), begin fires automatically on the first tick; each tick
//     emits a battle_state_sync projection (snapshot_seq strictly increasing);
//   - Settlement: settle() → five-segment close-out (finish) → battle_result
//     dispatched back (replay_hash = hash-chain tail, cross-machine replay check)
//     → self-teardown (finished(), host reaps — teardown = post-settlement
//     self-teardown §3);
//   - Crash invalidates (§7(a)): abandon() crash injection point — no result is
//     dispatched (production death surface = machined death event, consumed
//     host-side via notify_crash).
//
// Result capture: this class IS the runtime's IRewardSink — settle_rewards calls
// into this class per player_id in total order (zero scores included), appended to
// the result parallel arrays; real Zone-side accounting lives on the host
// (AvatarRewardSink); the instance side only emits, never ingests.
//
// Single-thread discipline (same as discovery): on_envelope/tick/settle are all
// driven by the host timer/pump thread, no internal locks; cadence (20-50ms,
// configurable) is injected by the caller, no clock dependency.

#include "apollo/game/battle/battle_runtime.hpp"
#include "apollo/game/battle/offload_wire.hpp"

#include <cstdint>
#include <memory>
#include <vector>

namespace apollo::game::battle::offload {

class InstanceOffloadNode : public apollo::game::battle::IRewardSink {
public:
    // uplink: upstream transport (instance→Zone direction); world_seed: seed
    // injection point (same binary, same determinism domain across machines §6; the
    // seed source for quadruple recomputation awaits the baseappmgr domain ruling)
    explicit InstanceOffloadNode(IOffloadTransport& uplink,
                                 std::uint64_t world_seed = 0);

    // —— upstream envelope entry (called directly by the host pump) ——
    // Accepts spawn_request (once) and battle_input; other families/illegal
    // transitions → false.
    bool on_envelope(const OffloadEnvelope& envelope);

    // —— instance tick-axis drive (cadence injected by the host timer) ——
    // Consumes inputs up to the tick (held over before it, dropped when late);
    // after begin, each tick emits a state_sync.
    bool tick(std::uint64_t tick);

    // —— settlement close-out → battle_result → self-teardown ——
    bool settle();

    // Crash injection point (§7(a): no result dispatched; the host learns via the
    // death surface)
    void abandon();

    bool spawned() const { return spawned_; }
    bool finished() const { return finished_; }   // settled and self-torn down (host reaps)
    bool abandoned() const { return abandoned_; } // voided
    std::uint64_t instance_id() const { return instance_id_; }
    std::int32_t tick_interval_ms() const { return tick_interval_ms_; }
    std::int64_t last_tick() const { return last_tick_; }
    std::uint64_t snapshot_seq() const { return snapshot_seq_; }
    std::size_t pending_inputs() const { return inbox_.size(); }

    // IRewardSink: captures settlement rewards into the result parallel arrays
    // (invoked in total order by settle_rewards)
    void on_reward(std::uint64_t player_id, std::int64_t score) override;

private:
    bool ensure_begun();

    IOffloadTransport& uplink_;
    std::uint64_t world_seed_;
    std::uint64_t instance_id_ = 0;
    std::int32_t tick_interval_ms_ = 0;
    bool spawned_ = false;
    bool begun_ = false;
    bool finished_ = false;
    bool abandoned_ = false;
    std::int64_t last_tick_ = -1;
    std::uint64_t snapshot_seq_ = 0;
    std::unique_ptr<apollo::game::battle::BattleRuntime> runtime_;
    std::vector<BattleInputMsg> inbox_; // inputs pending advancement (aligned to the instance tick axis)
    std::vector<std::int64_t> result_player_ids_;
    std::vector<std::int64_t> result_scores_;
};

} // namespace apollo::game::battle::offload
