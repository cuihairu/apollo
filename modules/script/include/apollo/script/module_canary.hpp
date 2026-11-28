#pragma once

// §3.2 Phase C canary observation-window primitive: after the table swap commit, count
// this module's faults within the observation window and flag it unhealthy early once
// over threshold. promote (full rollout) and rollback (swap back to the old table) are
// driven by the control plane through the existing surfaces (commit_module /
// rollback_module) per the verdict — this surface owns no second table-swap path and
// does no thread scheduling (tick() is called beat by beat by the control plane on the
// owning thread, same as the §7.1 tick window discipline).
//
// Fault attribution: the per-module fault ledger inside ScriptRuntime (breaker_on_fault
// of call_module is the sole attribution point for module-level faults); the observation
// window is counted in runtime ticks (fed by the host via set_tick), and faults that
// predate begin() stay out of the window.

#include <cstdint>
#include <string>

namespace apollo::script {

class ScriptRuntime;

struct CanaryParams {
    std::uint64_t observe_ticks = 100;  // observation window length (in ticks)
    std::uint64_t fault_threshold = 0;  // fault ceiling for this module within the window; over = unhealthy
};

class ModuleCanary {
public:
    ModuleCanary(ScriptRuntime& rt, std::string module, CanaryParams params);

    // Call after the commit (prepare+commit or swap): the window starts at the
    // runtime's current tick.
    void begin();

    // Called by the control plane every tick (owning thread). Over threshold ends the
    // observation early (early failure saves the rest of the window).
    void tick();

    // true once the window is full or the threshold is exceeded; false if begin() was
    // not called or the window is not yet full.
    [[nodiscard]] bool finished() const { return finished_; }

    // Query after finished(): faults within the window ≤ threshold (pre-begin faults
    // are not counted).
    [[nodiscard]] bool healthy() const;

    // Number of faults attributed to this module within the window ([begin_tick, now]).
    [[nodiscard]] std::uint64_t window_faults() const;

    [[nodiscard]] const std::string& module() const { return module_; }

private:
    ScriptRuntime& rt_;
    std::string module_;
    CanaryParams params_;
    std::uint64_t begin_tick_ = 0;
    std::uint64_t ticks_left_ = 0;
    bool begun_ = false;
    bool finished_ = false;
};

}  // namespace apollo::script
