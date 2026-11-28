#pragma once

// PCG32 and substream derivation (battle-determinism §4 — randomness, the fourth of the four determinism constraints)
//
// Algorithm provenance: PCG-XSH-RR 64/32 and splitmix64 are public-domain algorithms published by Melissa O'Neill
// (<www.pcg-random.org>); this repo is a minimal from-scratch implementation taking only the algorithm proper,
// pulling in none of its reference code or dependencies.
//
// Placement (battle-determinism §8 P1): the RNG substream component ships with the base module (same family as the timer wheel);
// drops/AI/proc chains and every other game domain consume it — the battle module does not own the RNG in reverse.
//
// Contract (battle-determinism §4):
// - No global RNG state and no continue-the-stream-by-call-count cursor — any (tick, stream_id)
//   derives an independent substream, so call-order changes never drift and any tick replays independently;
// - stream_id domains: combat_roll (hit/crit/resist) / drop (loot) /
//   ai_decision (AI decisions) / proc (proc chains) — systems never share substreams.

#include <cstdint>

namespace apollo::base {

// Random substream domains (battle-determinism §4 stream_id domains)
enum class StreamId : std::uint64_t {
    CombatRoll = 1,  // Hit/crit/resist
    Drop       = 2,  // Drops
    AiDecision = 3,  // AI decisions (recomputed, not recorded)
    Proc       = 4,  // Proc chains
};

// splitmix64: scatter an arbitrary 64-bit key into a uniform distribution (used for substream derivation)
inline std::uint64_t splitmix64(std::uint64_t x) noexcept {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

// PCG-XSH-RR 64/32 (minimal implementation: seed + next_uint32 + next_double)
class Pcg32 {
public:
    Pcg32() = default;

    // Seed with (initstate, stream); stream is the substream number (odd-ification built in)
    void seed(std::uint64_t initstate, std::uint64_t stream) noexcept {
        state_ = 0;
        inc_ = (stream << 1) | 1ULL;
        next_uint32();
        state_ += initstate;
        next_uint32();
    }

    std::uint32_t next_uint32() noexcept {
        const std::uint64_t old = state_;
        state_ = old * 6364136223846793005ULL + inc_;
        const std::uint32_t xorshifted =
            static_cast<std::uint32_t>(((old >> 18) ^ old) >> 27);
        const std::uint32_t rot = static_cast<std::uint32_t>(old >> 59);
        return (xorshifted >> rot) | (xorshifted << ((-rot) & 31U));
    }

    // Uniform on [0,1) (24-bit precision — enough for combat rolls and bit-exact across platforms)
    double next_double() noexcept {
        return static_cast<double>(next_uint32() >> 8) / 16777216.0;
    }

private:
    std::uint64_t state_ = 0;
    std::uint64_t inc_ = 0;
};

// Substream derivation: (world_seed, tick, stream_id) → an independent substream (pure function; the concrete form of battle-determinism
// §4 `pcg32_init(splitmix64(world_seed, tick, stream_id))`).
// The same triple yields the same sequence on any machine and in any call order.
inline Pcg32 derive_substream(std::uint64_t world_seed, std::uint64_t tick,
                              StreamId stream_id) noexcept {
    const std::uint64_t initstate =
        splitmix64(world_seed ^ splitmix64(tick * 0x9E3779B97F4A7C15ULL));
    const std::uint64_t stream =
        splitmix64(static_cast<std::uint64_t>(stream_id) + 0xDA3E39CB3B041B68ULL);
    Pcg32 rng;
    rng.seed(initstate, stream);
    return rng;
}

} // namespace apollo::base
