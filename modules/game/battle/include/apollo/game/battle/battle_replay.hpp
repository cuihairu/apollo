#pragma once

// Battle replay quadruple and rolling hash chain (P2-2; battle-determinism §3)
//
// Contract (battle-determinism §3):
// - A reproducible battle = the quadruple (binary_id, world_seed, starting snapshot
//   position, input sequence);
// - Recomputation replays tick by tick; at the end of each tick the battle event
//   stream is hashed in canonical order (entity_id) into a rolling hash, compared
//   against the live run tick by tick — the first divergence point is exactly where
//   cheating/defects localize;
// - The two replay forms are kept apart: event-stream re-enactment (cheap,
//   presentation layer) vs recomputed replay (expensive, on demand). This header
//   carries only the shared record and hash components; the re-enactor lands with
//   the P4 verification service.
//
// Canonical order: within a tick, events are sorted ascending by (entity_id, kind,
// value) and then folded into the hash chain — production order in the simulation
// segment is unconstrained (constraint (3) iteration order); the
// settlement/accounting segment normalizes it through sorting.

#include <cstdint>
#include <vector>

namespace apollo::game::battle {

// Replay quadruple (battle-determinism §3)
struct ReplayTuple {
    std::uint64_t binary_id = 0;     // program version fingerprint (build fingerprint; semantics defined by the verification service)
    std::uint64_t world_seed = 0;    // world seed (root of substream derivation)
    std::uint64_t snapshot_pos = 0;  // starting snapshot position (locator inside snapshot storage)
    // Input sequence: the set of player intents, ascending by tick (carried as
    // encoded uint64 in the skeleton phase; protocolization comes with the P2-3
    // contract revision)
    std::vector<std::uint64_t> inputs;
};

// One battle event (adjudication output: the event stream = all adjudication
// results of a battle)
struct BattleEvent {
    std::uint32_t tick = 0;         // tick of occurrence
    std::uint64_t entity_id = 0;    // canonical-order primary key
    std::uint32_t kind = 0;         // event kind (domain-local number; mapping comes with the gameplay batch)
    std::int32_t value = 0;         // numeric payload (damage/reward amount, etc.)
};

// FNV-1a 64: folding function of the rolling hash chain (public algorithm, no
// secrecy needed, serves only as a consistency fingerprint)
inline std::uint64_t fnv1a64_step(std::uint64_t h, std::uint64_t v) noexcept {
    h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    h *= 0x100000001B3ULL;
    return h;
}

// Fold one event into the chain (fixed-width field encoding, bit-exact across platforms)
inline std::uint64_t hash_chain_step(std::uint64_t h, const BattleEvent& e) noexcept {
    h = fnv1a64_step(h, e.tick);
    h = fnv1a64_step(h, e.entity_id);
    h = fnv1a64_step(h, e.kind);
    h = fnv1a64_step(h, static_cast<std::uint32_t>(e.value));
    return h;
}

// Canonical-order comparator: within a tick, ascending (entity_id, kind, value)
// (constraint (3) settlement-segment total order)
inline bool battle_event_canonical_less(const BattleEvent& a, const BattleEvent& b) noexcept {
    if (a.entity_id != b.entity_id) return a.entity_id < b.entity_id;
    if (a.kind != b.kind) return a.kind < b.kind;
    return a.value < b.value;
}

} // namespace apollo::game::battle
