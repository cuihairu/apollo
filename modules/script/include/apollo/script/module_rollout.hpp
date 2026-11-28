#pragma once

// §3.2 Phase A engineering-plane delivery orchestration (canary per scene thread): one
// preparation → delivery to multiple targets → canary observation verdict → full
// promotion / rollback.
//
// Why "staged + pending queues" instead of a synchronous walk: canary granularity is
// per scene thread (scripting-lua §3.2), one state per thread (§2) — a Phase B commit
// must run at the owning thread's tick boundary, which one loop cannot do across threads
// synchronously. The orchestrator therefore only produces prepared artifacts and
// advances verdicts; the control plane feeds each step into the corresponding target
// scene thread's task queue via the pending_* queues (same delivery pattern as §7.1
// attach) and feeds results back. A single-gameThread host may drive it sequentially in
// place (the equivalent synchronous form).
//
// Two-stage design: prepare() runs compile/evaluate/smoke in a dedicated preparation
// sandbox (a ScriptRuntime owned by this orchestrator); one preparation serves all
// targets (the same PreparedModule handoff, with Phase A's in-process bytecode
// discipline); commit_target() goes through the existing ScriptRuntime::commit_module
// surface (O(1) table swap at the tick boundary). This surface owns no second swap path.
//
// Verdict: one ModuleCanary per (canary target, module) (Phase C primitive), with the
// observation window starting at T0 = "all canary targets committed" (each target's
// window starts at its own runtime's current tick). Any canary over threshold = early
// unhealthy verdict (no wait for a full window) → roll back already-committed canary
// targets; all windows full and healthy = healthy verdict → promote to the remaining
// targets. A promote failure is a per-target error (the healthy verdict stands, the
// target remains on its pre-patch version, and retries are left to the host).
//
// Reuse: one orchestrator instance can run multiple rounds serially (precondition for
// start: only a terminal state allows prepare again). The preparation sandbox is
// retained with the instance, so already-prepared dependencies stay visible across
// rounds (same accumulation discipline as the prepare_module preparation surface).
//
// Threading discipline: this surface holds no locks and does no cross-thread
// scheduling; call each method on the thread required by its contract.

#include "apollo/script/module_canary.hpp"
#include "apollo/script/script_runtime.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace apollo::script {

// Module awaiting delivery (source validated by patch_loader plus version/dependency
// declarations supplied by the control plane).
struct RolloutModule {
    std::string name;
    std::uint64_t version = 0;
    std::vector<std::string> deps;
    std::string source;  // input to prepare
};

// Delivery target: a runtime per scene thread (the post-bridge form of
// Scene::attach_script). The orchestrator does not own the runtime; key lets the host
// align it with scene/thread identity.
struct RolloutTarget {
    std::string key;
    ScriptRuntime* rt = nullptr;
};

enum class RolloutState {
    kIdle,        // not prepared
    kFailed,      // preparation/parameter failure (terminal) — no target touched
    kCanaryPending,   // canary targets awaiting commit
    kObserving,       // all canary targets committed, observation window running
    kPromoting,       // healthy verdict, non-canary targets awaiting commit
    kRollingBack,     // unhealthy verdict, committed canary targets awaiting rollback
    kPromoted,    // terminal: full promotion complete
    kRolledBack,  // terminal: canary rolled back
};

// Per-target status snapshot (for presentation on the observation surface; key order =
// registration order).
struct TargetStatus {
    std::string key;
    bool canary = false;
    bool committed = false;       // the full patch set for this round is active on the target
    bool rolled_back = false;     // rollback step has been executed
    std::uint64_t window_faults = 0;  // attributed faults in the observation window (summed over modules)
    std::vector<std::string> errors;  // delivery/rollback error lines for this target
};

class ModuleRollout {
public:
    ModuleRollout(std::vector<RolloutTarget> targets,
                  ScriptConfig preparer_config = {});

    // Phase A: prepare the whole set in topological order (dependencies first). Invalid
    // arguments / dependency cycle / preparation failure → false + errors(), state
    // kFailed, no target touched. Calling again is allowed only from a terminal state
    // (including kFailed); calls in an in-flight state are likewise rejected.
    bool prepare(std::vector<RolloutModule> modules,
                 const std::vector<std::string>& canary_keys,
                 CanaryParams params);

    // pending queues = control-plane split-delivery surface (one pending target key per
    // entry, in registration order).
    [[nodiscard]] std::vector<std::string> pending_canary() const;
    [[nodiscard]] std::vector<std::string> pending_promote() const;
    [[nodiscard]] std::vector<std::string> pending_rollback() const;

    // Phase B: deliver the whole set at the target owning thread's tick boundary
    // (topological order, stop at first failure).
    // No-op silently on phase/role mismatch (uniform per-frame driving by the host is a
    // legal usage).
    void commit_target(const std::string& key);
    // Phase C: advance the observation windows of all modules on this canary target;
    // when the canary set advances as a whole, this orchestrator evaluates the verdict
    // (any window unhealthy = early failure → switch to rollback; all windows full and
    // healthy = switch to promotion).
    void observe_target(const std::string& key);
    // Unhealthy phase: roll back the whole set in reverse topological order
    // (rollback_module is the existing surface; no frozen region = refuse rollback,
    // recorded as a per-target error — a newly installed module has nothing to roll
    // back to, per the existing surface's semantics).
    void rollback_target(const std::string& key);

    [[nodiscard]] RolloutState state() const { return state_; }
    [[nodiscard]] const std::vector<std::string>& errors() const {
        return errors_;
    }
    [[nodiscard]] std::vector<TargetStatus> statuses() const;

private:
    struct Entry {
        RolloutTarget target;
        bool canary = false;
        bool commit_attempted = false;
        bool committed = false;
        bool rollback_attempted = false;
        std::vector<ModuleCanary> canaries;
        std::uint64_t window_faults = 0;
        std::vector<std::string> errors;
    };

    // Prepare the whole set in topological order (stop at first failure, reason recorded
    // in errors_). Returns true on success.
    bool prepare_set_(const std::vector<RolloutModule>& modules);
    // Kahn topological sort: take ready nodes in input order (deterministic). Returns
    // false on cycles/missing entries.
    static bool topological_order_(const std::vector<RolloutModule>& modules,
                                   std::vector<std::size_t>& out);
    Entry* find_(const std::string& key);
    void begin_canaries_();
    void evaluate_();
    bool promote_all_attempted_() const;
    bool rollback_all_attempted_() const;

    ScriptConfig preparer_config_;
    std::unique_ptr<ScriptRuntime> preparer_;  // created lazily, retained across rounds
    std::vector<PreparedModule> prepared_;     // artifacts in topological order
    std::vector<Entry> entries_;
    CanaryParams params_;
    RolloutState state_ = RolloutState::kIdle;
    std::vector<std::string> errors_;
};

}  // namespace apollo::script
