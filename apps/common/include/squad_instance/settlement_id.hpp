// Settlement ID simulated generation domain (L132 "the stable gameplay/settlement ID validates simulated
// generations").
//
// Gap: the instance number is a bare in-process counter within a cell (World::create_instance's
// next_instance_id_ starts at 1 and resets to 1 on restart); using it directly as the settlement ID collides
// in two dimensions -- (1) the same cell process re-mints the same number for a new instance after a restart;
// (2) multiple cells coexisting each mint numbers from 1. The Base-side dedup loop judges duplicates by the
// single settlement_id key, so a cross-generation collision misjudges a legitimate new-generation settlement
// as duplicate = silently dropped rewards (the same family of gaps as "delete the record first = permanently
// lost rewards with no way to trace").
//
// Contract (same idiom as D10 gateway_id_base, "high-bit identity domain | low-bit counter"):
//   settlement_id = (salt << 32) | instance_id
//   salt = FNV-1a 32-bit (world_id, cell_id, start_epoch) folded into 31 bits
//   (0 is reserved: no salt configured = legacy contract using instance_id directly, zero regression to
//   existing behavior; when the fold yields 0 take 1, so a configured side never degrades to the legacy
//   contract). start_epoch is the registration incarnation epoch (self-minted from steady_now_ms, strictly
//   increases across restarts) -- cross-process generations always differ; cell_id distinguishes parallel
//   cells; world_id distinguishes worlds. Within one generation the salt is constant: retries and
//   receipt-loss replays reuse the same ID, and the Base dedup contract is unchanged.
//
// Edge: when instance_id >= 2^32 it is deterministically folded into the low-bit domain via
// id ^ (id >> 32) -- that domain is only reachable by creating >4 billion instances within a single process
// lifetime (unreachable in practice); the fold keeps the same instance stable within one generation (retries
// do not change the key), and cross-instance collisions exist only in that unreachable domain.
#pragma once

#include <cstdint>

namespace squad_instance {

// Process incarnation salt: FNV-1a 32-bit byte-by-byte fold of (world_id, cell_id, start_epoch), keeping 0
// reserved (unconfigured semantics) and folding 0 -> 1 (a configured side never degrades to the legacy
// contract).
inline std::uint64_t settlement_id_salt(std::uint32_t world_id,
                                        std::uint64_t cell_id,
                                        std::uint64_t start_epoch) noexcept {
    const std::uint64_t inputs[3] = {world_id, cell_id, start_epoch};
    std::uint32_t hash = 2166136261u;  // FNV-1a offset basis
    for (const auto value : inputs) {
        for (int shift = 0; shift < 64; shift += 8) {
            hash ^= static_cast<std::uint32_t>((value >> shift) & 0xFFu);
            hash *= 16777619u;  // FNV-1a prime
        }
    }
    const auto salt = static_cast<std::uint64_t>(hash & 0x7FFFFFFFu);
    return salt == 0 ? 1 : salt;
}

// Settlement idempotency key assembly: no salt configured (0) = use instance_id directly (zero regression to
// the legacy contract); configured = (salt << 32) | low instance number (over-wide instance numbers fold
// deterministically, see the header note above).
inline std::uint64_t compose_settlement_id(std::uint64_t salt,
                                           std::uint64_t instance_id) noexcept {
    if (salt == 0) return instance_id;
    const auto low = instance_id < (std::uint64_t{1} << 32)
                         ? instance_id
                         : (instance_id ^ (instance_id >> 32)) & 0xFFFFFFFFu;
    return (salt << 32) | low;
}

}  // namespace squad_instance
