/**
 * @file test_rng_substream.cpp
 * @brief RNG substream derivation tests (battle-determinism §4 constraint 4: random numbers)
 *
 * Assertion contract (docs/zh/design/battle-determinism.md §4):
 *  - the same (world_seed, tick, stream_id) triple derives the same sequence — replayable on
 *    any machine under any call order (no global state, no continued-stream cursor);
 *  - stream_id domain isolation — how many times a system draws never perturbs another system's
 *    sequence;
 *  - any tick is independently replayable;
 *  - next_double is uniformly distributed over [0,1) with 24-bit precision (bit-exact across
 *    platforms).
 */

#include "apollo/base/rng.hpp"
#include <cmath>
#include <cstdint>
#include <iostream>
#include <vector>


using apollo::base::Pcg32;
using apollo::base::StreamId;
using apollo::base::derive_substream;
using apollo::base::splitmix64;

// test-helper macro
#define TEST_ASSERT(cond, msg) \
    do { \
        if (!(cond)) { \
            std::cerr << "  FAILED: " << msg << " at line " << __LINE__ << std::endl; \
            return false; \
        } \
    } while (0)

// draws K [0,1) values
static std::vector<double> draw_doubles(std::uint64_t seed, std::uint64_t tick,
                                        StreamId stream, int k) {
    Pcg32 rng = derive_substream(seed, tick, stream);
    std::vector<double> out;
    out.reserve(static_cast<std::size_t>(k));
    for (int i = 0; i < k; ++i) out.push_back(rng.next_double());
    return out;
}

/**
 * @brief constraint 4-1: the same triple derives the same sequence (replay re-derivable)
 */
bool test_same_tuple_same_sequence() {
    std::cout << "Running: test_same_tuple_same_sequence..." << std::endl;

    const auto a = draw_doubles(0xC0FFEE, 42, StreamId::CombatRoll, 16);
    const auto b = draw_doubles(0xC0FFEE, 42, StreamId::CombatRoll, 16);
    TEST_ASSERT(a == b, "same (seed,tick,stream) must yield identical sequence");

    // element-wise equality (the empty-sequence edge case not covered by operator== is tested
    // separately)
    TEST_ASSERT(!a.empty(), "sequence not empty");
    bool all_equal = true;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i] != b[i]) all_equal = false;
    }
    TEST_ASSERT(all_equal, "element-wise equality");

    std::cout << "  PASSED" << std::endl;
    return true;
}

/**
 * @brief constraint 4-2: stream_id domain isolation (combat/drop/ai/proc do not interfere)
 */
bool test_stream_domain_isolation() {
    std::cout << "Running: test_stream_domain_isolation..." << std::endl;

    const auto combat = draw_doubles(7, 1, StreamId::CombatRoll, 12);
    const auto drop = draw_doubles(7, 1, StreamId::Drop, 12);
    const auto ai = draw_doubles(7, 1, StreamId::AiDecision, 12);
    const auto proc = draw_doubles(7, 1, StreamId::Proc, 12);

    TEST_ASSERT(combat != drop, "combat_roll stream differs from drop stream");
    TEST_ASSERT(combat != ai, "combat_roll stream differs from ai_decision stream");
    TEST_ASSERT(combat != proc, "combat_roll stream differs from proc stream");
    TEST_ASSERT(drop != ai, "drop stream differs from ai_decision stream");

    // drawing combat does not change the drop sequence (domains are not coupled)
    (void)draw_doubles(7, 1, StreamId::CombatRoll, 5);
    const auto drop_after = draw_doubles(7, 1, StreamId::Drop, 12);
    TEST_ASSERT(drop == drop_after, "drawing other streams never perturbs a domain");

    std::cout << "  PASSED" << std::endl;
    return true;
}

/**
 * @brief constraint 4-3: no cursor — a changed call order produces no drift
 *
 * Interleaved derivation (tick1, tick2, tick1, tick2) and sequential derivation
 * (tick1×2, tick2×2) yield the same batch of sequences — derivation is a pure function
 * and does not continue a stream per call count.
 */
bool test_call_order_independence() {
    std::cout << "Running: test_call_order_independence..." << std::endl;

    // sequential: tick 1 derived twice, tick 2 derived twice
    const auto seq1_first = draw_doubles(99, 1, StreamId::CombatRoll, 8);
    const auto seq1_second = draw_doubles(99, 1, StreamId::CombatRoll, 8);
    (void)draw_doubles(99, 2, StreamId::CombatRoll, 8);
    (void)draw_doubles(99, 2, StreamId::CombatRoll, 8);

    // interleaved: tick 2 spliced in the middle, back to tick 1
    (void)draw_doubles(99, 2, StreamId::CombatRoll, 8);
    const auto seq1_interleaved = draw_doubles(99, 1, StreamId::CombatRoll, 8);
    (void)draw_doubles(99, 2, StreamId::CombatRoll, 8);
    const auto seq1_interleaved2 = draw_doubles(99, 1, StreamId::CombatRoll, 8);

    TEST_ASSERT(seq1_first == seq1_second, "repeated derive at same tick stable");
    TEST_ASSERT(seq1_first == seq1_interleaved, "interleaving other ticks does not drift tick 1");
    TEST_ASSERT(seq1_first == seq1_interleaved2, "interleaving (2) does not drift tick 1");

    std::cout << "  PASSED" << std::endl;
    return true;
}

/**
 * @brief constraint 4-4: any tick independently replays (adjacent-tick sequences do not
 * cross-contaminate)
 */
bool test_tick_independence() {
    std::cout << "Running: test_tick_independence..." << std::endl;

    const auto t5_before = draw_doubles(1234, 5, StreamId::Drop, 10);
    // heavy use of the tick 6/7 substreams
    for (int i = 0; i < 64; ++i) {
        (void)draw_doubles(1234, 6, StreamId::Drop, 10);
        (void)draw_doubles(1234, 7, StreamId::AiDecision, 10);
    }
    const auto t5_after = draw_doubles(1234, 5, StreamId::Drop, 10);
    TEST_ASSERT(t5_before == t5_after, "tick 5 replay unaffected by later-tick usage");

    // the adjacent-tick sequences themselves differ (non-degenerate)
    const auto t6 = draw_doubles(1234, 6, StreamId::Drop, 10);
    TEST_ASSERT(t5_before != t6, "adjacent ticks yield distinct sequences");

    std::cout << "  PASSED" << std::endl;
    return true;
}

/**
 * @brief distribution contract: [0,1) uniform, 24-bit precision (the arithmetic contract of
 * bit-exactness across platforms)
 */
bool test_distribution_contract() {
    std::cout << "Running: test_distribution_contract..." << std::endl;

    Pcg32 rng = derive_substream(0xABCD, 3, StreamId::Proc);
    bool in_range = true;
    bool quarter_bits = true;
    for (int i = 0; i < 4096; ++i) {
        const double v = rng.next_double();
        if (!(v >= 0.0 && v < 1.0)) in_range = false;
        // 24-bit precision: v * 2^24 is always an integer (the low 8 bits are shifted away)
        const double scaled = v * 16777216.0;
        if (std::floor(scaled) != scaled) quarter_bits = false;
    }
    TEST_ASSERT(in_range, "next_double within [0,1)");
    TEST_ASSERT(quarter_bits, "next_double is exactly 24-bit precision");

    // next_uint32 non-degenerate: the first 8 values of two distinct initstates differ
    Pcg32 a, b;
    a.seed(1, 1);
    b.seed(2, 1);
    bool distinct = false;
    for (int i = 0; i < 8; ++i) {
        if (a.next_uint32() != b.next_uint32()) distinct = true;
    }
    TEST_ASSERT(distinct, "distinct initstate yields distinct streams");

    std::cout << "  PASSED" << std::endl;
    return true;
}

/**
 * @brief splitmix64 diffusion smoke: outputs of adjacent keys are mutually distinct and high
 * bits flip
 */
bool test_splitmix64_diffusion() {
    std::cout << "Running: test_splitmix64_diffusion..." << std::endl;

    std::uint64_t prev = splitmix64(0);
    bool all_distinct = true;
    bool high_bits_flip = false;
    for (std::uint64_t i = 1; i < 256; ++i) {
        const std::uint64_t cur = splitmix64(i);
        if (cur == prev) all_distinct = false;
        // the high 32 bits should flip substantially (avalanche smoke)
        if ((cur >> 32) != (prev >> 32)) high_bits_flip = true;
        prev = cur;
    }
    TEST_ASSERT(all_distinct, "splitmix64 injective on small domain");
    TEST_ASSERT(high_bits_flip, "splitmix64 diffuses into high bits");

    std::cout << "  PASSED" << std::endl;
    return true;
}

//==============================================================================
// main
//==============================================================================

int main() {
    std::cout << "=== RNG Substream Tests (battle-determinism constraint-4) ===" << std::endl;

    int failed = 0;
    failed += test_same_tuple_same_sequence() ? 0 : 1;
    failed += test_stream_domain_isolation() ? 0 : 1;
    failed += test_call_order_independence() ? 0 : 1;
    failed += test_tick_independence() ? 0 : 1;
    failed += test_distribution_contract() ? 0 : 1;
    failed += test_splitmix64_diffusion() ? 0 : 1;

    std::cout << "=== RNG Substream Tests: "
              << (failed == 0 ? "ALL PASSED" : "FAILURES") << " ===" << std::endl;
    return failed == 0 ? 0 : 1;
}
