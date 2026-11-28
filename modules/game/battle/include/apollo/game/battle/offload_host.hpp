#pragma once

// InstanceOffloadHost: offload demand-side / Zone-side skeleton (P3-1 batch 2;
// battle-instance-offload §4 ruled (b) on-demand spawn request protocol + ADR-017
// ack-on-accept compatibility note: intake-point receipt ≠ readiness — readiness is
// visible via the directory's Advertise).
//
// Lifecycle (one-way, illegal transitions rejected — same discipline as the
// BattlePhase/Instance eight-state machine):
//   Requesting →(spawn_reply accepted=1)→ Accepted
//              →(notify_ready: directory Advertise consumption hook)→ Running
//              →(battle_state_sync watermark advancing)→ Running …
//              →(battle_result)→ Settled (terminal: teardown = post-settlement
//                                self-teardown §3)
//   Requesting →(spawn_reply accepted=0)→ Rejected (terminal: full/unregistered template)
//   Requesting/Accepted/Running →(notify_crash: machined death event consumption hook)
//                              → Voided (terminal: §7(a) crash invalidates, no further
//                                       result intake)
//
// Result dispatch (Result Dispatcher one-way, §3): battle_result.player_ids/scores
// are accounted per player through IRewardSink semantics (production implementation =
// AvatarRewardSink, P2-4); battle only emits, never ingests — this class writes back
// no instance state at all.
//
// Single-thread discipline (same as discovery): request/notify/on_envelope are all
// pumped by the driver thread, no internal locks; the transport substrate is injected
// via IOffloadTransport (swapping the substrate at M1 leaves this class untouched).

#include "apollo/game/battle/battle_runtime.hpp"
#include "apollo/game/battle/offload_wire.hpp"

#include <cstdint>
#include <optional>
#include <unordered_map>

namespace apollo::game::battle::offload {

class InstanceOffloadHost {
public:
    enum class InstancePhase : std::uint8_t {
        Requesting = 0, // spawn_request sent, no intake receipt yet
        Accepted = 1,   // intake receipt received (ack-on-accept), instance spinning up
        Running = 2,    // after ready (notify_ready): inputs injectable, projection/result receivable
        Settled = 3,    // settlement result received (terminal: instance torn itself down, host reaps the entry)
        Rejected = 4,   // intake rejected (terminal)
        Voided = 5,     // crash voided (terminal: §7(a))
    };

    // downlink: downstream transport (Zone→instance direction); result_sink:
    // result accounting outlet (non-owning observer pointer; production =
    // Zone-side AvatarRewardSink)
    explicit InstanceOffloadHost(IOffloadTransport& downlink,
                                 apollo::game::battle::IRewardSink* result_sink = nullptr);

    // —— on-demand spawn request protocol (§4(b)) ——
    // Initiates spin-up; duplicate instance_id or transport refusing the send →
    // false (nothing sent, nothing recorded).
    bool request_spawn(const InstanceSpawnRequest& request);

    // —— ready/crash consumption hooks (production: driven by the directory
    // plane / machined death events) ——
    bool notify_ready(std::uint64_t instance_id); // Accepted → Running (all others rejected)
    bool notify_crash(std::uint64_t instance_id); // not yet terminal → Voided (terminal: rejected)

    // —— data plane (accepted only while Running) ——
    bool send_battle_input(const BattleInputMsg& input);

    // —— downstream envelope entry (called directly by the transport pump) ——
    // Accepts only the battle-instance family (is_offload_msg); illegal payload or
    // illegal transition → false.
    bool on_envelope(const OffloadEnvelope& envelope);

    // Queries
    std::optional<InstancePhase> phase(std::uint64_t instance_id) const;
    std::uint64_t last_snapshot_seq(std::uint64_t instance_id) const; // 0 = no projection received
    std::size_t tracked() const { return instances_.size(); }

private:
    struct InstanceState {
        InstancePhase phase = InstancePhase::Requesting;
        std::uint64_t snapshot_seq = 0; // projection watermark (strictly increasing, same source as attribute-sync)
    };

    IOffloadTransport& downlink_;
    apollo::game::battle::IRewardSink* result_sink_;
    std::unordered_map<std::uint64_t, InstanceState> instances_;
};

} // namespace apollo::game::battle::offload
