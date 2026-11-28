#pragma once

// Backpressure watermark (net M1 core, increment 3; net-abstraction §4.2
// four-level watermark plus the §5.7 "no trimming between servers"
// boundary).
//
// Criterion = send queue byte occupancy / capacity (§5.8: the watermark sits
// on the ring, not on the socket — one criterion shared by both transport
// families). The four-level behavior table (§4.2) projected onto the
// inter-process segment:
//   ok   < 50%        send everything
//   soft 50–75%       reject new Droppable (no trimming of what is already
//                     queued — no trim on the link side; the "drop oldest"
//                     refinement belongs to M2+, mirroring the precedent of
//                     G-2's mirror-flow declaration bit)
//   hard 75–95%       same as soft (no LOW/NORM tiered trim on the link side)
//   cut  ≥ 95%        freeze new Reliable enqueues (Control excepted); a
//                     sustained cut for N ms → disconnect
//
// offer return-code philosophy (§5.2): no queueing, no blocking, the decision
// returns to the caller. The verdict is a pure function (occupancy → gate);
// the clock only feeds the cut-sustain timer (now_ms injected by the host
// pump, so it is testable).

#include <cstdint>

namespace apollo::net::link {

enum class SendCode { kAccepted, kBackPressured };

// Message classes (§5.7: droppability belongs to the message class
// declaration; the link side has three tiers — reliable/droppable/control).
enum class SendClass {
    kControl,    // link's own frames (Hello/Ack/Ping/Pong) — separate small budget, never rejected by backpressure
    kReliable,   // must not be lost (RemoteEntityCall default, the attributes family)
    kDroppable,  // declared droppable (mirror-flow drop-oldest etc.; rejected from soft onward)
};

enum class WatermarkLevel { kOk, kSoft, kHard, kCut };

struct WatermarkConfig {
    std::uint64_t capacity_bytes = 4 * 1024 * 1024;  // Queue capacity (the watermark denominator)
    // Thresholds are stored in per-mille units (avoiding floating point):
    // soft 500 / hard 750 / cut 950.
    std::uint64_t soft_permille = 500;
    std::uint64_t hard_permille = 750;
    std::uint64_t cut_permille = 950;
    // Separate budget for Control (§4.1: a dedicated small control queue
    // guarantees it never starves).
    std::uint64_t control_reserve_bytes = 16 * 1024;
};

class Watermark {
public:
    explicit Watermark(WatermarkConfig config);

    WatermarkLevel level(std::uint64_t occupancy_bytes) const;

    // Enqueue gate. occupancy = the existing occupancy at decision time
    // (excluding this request). size = bytes to be enqueued.
    SendCode admit(WatermarkLevel level, SendClass cls, std::uint64_t size) const;

    // Control uses its own budget: occupancy is the existing general
    // occupancy, control_occupancy the existing control-queue occupancy.
    SendCode admit_control(std::uint64_t occupancy_bytes, std::uint64_t control_occupancy_bytes,
                           std::uint64_t size) const;

    std::uint64_t capacity() const { return config_.capacity_bytes; }

private:
    WatermarkConfig config_;
};

// Cut-sustain timer (§4.2: sustained for N seconds → disconnect). now_ms is
// injected by the host pump (monotonic milliseconds).
class CutSustainer {
public:
    // Called while occupancy is at cut; passing false (not at cut) resets it.
    void update(bool at_cut, std::uint64_t now_ms);
    void reset() { since_ms_ = kNone; }
    bool sustained_for(std::uint64_t now_ms, std::uint64_t limit_ms) const;

private:
    static constexpr std::uint64_t kNone = ~std::uint64_t{0};
    std::uint64_t since_ms_ = kNone;
};

}  // namespace apollo::net::link
