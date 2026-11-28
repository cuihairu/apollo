#pragma once
//
// Head sampler (logging.md §5.1: default 1/10⁴, config constant, decided by
// the entry process; downstream propagates the flag and does not re-sample).
// Deterministic modulo counting (every-Nth) — tests can assert exact hit
// counts; for "locating slow links", non-randomized sampling is sufficient
// (its standing = observation sampling face, not a security face).
//
// dev override: APOLLO_TRACE_SAMPLE_RATE (positive integer = N in 1/N; 1 =
// sample everything; unset/bad value/0 = default 10000). Formation drills can
// set it to 1 to produce real span lines.

#include <atomic>
#include <cstdint>
#include <cstdlib>

namespace apollo::net::trace {

inline constexpr std::uint32_t kDefaultSampleRateDenom = 10000;

class HeadSampler {
public:
    explicit HeadSampler(std::uint32_t rate_denom = kDefaultSampleRateDenom)
        : rate_denom_(rate_denom == 0 ? 1 : rate_denom) {}

    // Head sampling decision (called once by the entry process for the first
    // message of each new chain; thread-safe — atomic advance, hit when
    // counter ≡ 0 (mod N); the first message always hits to self-prove
    // connectivity)
    bool should_sample() {
        return counter_.fetch_add(1, std::memory_order_relaxed) % rate_denom_ == 0;
    }

    std::uint32_t rate_denom() const { return rate_denom_; }

private:
    std::uint32_t rate_denom_;
    std::atomic<std::uint64_t> counter_{0};
};

// Reads APOLLO_TRACE_SAMPLE_RATE (dev face; in production the config
// constant assembling HeadSampler takes precedence — assembly face = at
// gateway configure time, -DAPOLLO_TRACE_SAMPLE_RATE=<N> pins the compile-time
// constant APOLLO_TRACE_SAMPLE_RATE_CONST and overrides this env face).
// Unset/empty/non-numeric/0 = default; overflow saturates to the default.
inline std::uint32_t sample_rate_from_env() {
    const char* v = std::getenv("APOLLO_TRACE_SAMPLE_RATE");
    if (v == nullptr || *v == '\0') return kDefaultSampleRateDenom;
    std::uint64_t n = 0;
    for (const char* p = v; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return kDefaultSampleRateDenom;
        n = n * 10 + static_cast<std::uint64_t>(*p - '0');
        if (n > 0xFFFFFFFFull) return kDefaultSampleRateDenom;
    }
    return n == 0 ? kDefaultSampleRateDenom : static_cast<std::uint32_t>(n);
}

}  // namespace apollo::net::trace
