// Backpressure watermark implementation (net M1 core, increment 3).

#include "apollo/net/link/watermark.hpp"

namespace apollo::net::link {

Watermark::Watermark(WatermarkConfig config) : config_(config) {}

WatermarkLevel Watermark::level(std::uint64_t occupancy_bytes) const {
    // Per-mille integer comparison: occupancy * 1000 vs threshold * capacity
    // (the 64-bit multiply cannot overflow: with capacity ≤ 2^40,
    // occupancy*1000 stays below 2^64).
    const std::uint64_t cap = config_.capacity_bytes;
    const std::uint64_t milli = cap == 0 ? 1000 : (occupancy_bytes * 1000) / cap;
    if (milli >= config_.cut_permille) {
        return WatermarkLevel::kCut;
    }
    if (milli >= config_.hard_permille) {
        return WatermarkLevel::kHard;
    }
    if (milli >= config_.soft_permille) {
        return WatermarkLevel::kSoft;
    }
    return WatermarkLevel::kOk;
}

SendCode Watermark::admit(WatermarkLevel level, SendClass cls, std::uint64_t size) const {
    switch (cls) {
        case SendClass::kControl:
            // Control frames bypass the main gate (independent budget, see
            // admit_control) — this is a defensive backstop that admits them.
            return SendCode::kAccepted;
        case SendClass::kReliable:
            // The cut tier freezes new enqueues (§4.2); soft/hard reject only
            // Droppable traffic, never reliable.
            return level >= WatermarkLevel::kCut ? SendCode::kBackPressured
                                                 : SendCode::kAccepted;
        case SendClass::kDroppable:
            // Reject new traffic from soft onward (no trimming on the link
            // side — §5.7; the "drop oldest" refinement belongs to M2+).
            return level >= WatermarkLevel::kSoft ? SendCode::kBackPressured
                                                  : SendCode::kAccepted;
    }
    return SendCode::kBackPressured;
}

SendCode Watermark::admit_control(std::uint64_t occupancy_bytes,
                                  std::uint64_t control_occupancy_bytes,
                                  std::uint64_t size) const {
    // Control has its own small independent budget (the inter-process version
    // of §4.1's "never starves"): admitted while within budget; the budget
    // being full too = the link is terminally sick (even heartbeats cannot go
    // out) — leave the verdict to the link layer.
    if (control_occupancy_bytes + size > config_.control_reserve_bytes) {
        return SendCode::kBackPressured;
    }
    (void)occupancy_bytes;
    return SendCode::kAccepted;
}

void CutSustainer::update(bool at_cut, std::uint64_t now_ms) {
    if (!at_cut) {
        since_ms_ = kNone;
        return;
    }
    if (since_ms_ == kNone) {
        since_ms_ = now_ms;
    }
}

bool CutSustainer::sustained_for(std::uint64_t now_ms, std::uint64_t limit_ms) const {
    return since_ms_ != kNone && now_ms - since_ms_ >= limit_ms;
}

}  // namespace apollo::net::link
