// §3.2 Phase A engineering-side delivery orchestration. Progression decisions
// are a pure state machine (no Lua contact); the actual table swap / rollback
// only goes through the existing ScriptRuntime face (commit_module /
// rollback_module).

#include "apollo/script/module_rollout.hpp"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace apollo::script {

ModuleRollout::ModuleRollout(std::vector<RolloutTarget> targets,
                             ScriptConfig preparer_config)
    : preparer_config_(std::move(preparer_config)),
      entries_(std::make_move_iterator(targets.begin()),
               std::make_move_iterator(targets.end())) {}

bool ModuleRollout::topological_order_(const std::vector<RolloutModule>& modules,
                                       std::vector<std::size_t>& out) {
    out.clear();
    out.reserve(modules.size());
    const std::size_t n = modules.size();
    std::map<std::string, std::size_t> index;
    for (std::size_t i = 0; i < n; ++i) {
        index[modules[i].name] = i;
    }
    // In-degree = number of dependencies inside the set (dependencies outside
    // the set do not take part in ordering — they are intercepted by the
    // dependency gate on the prepare / delivery face).
    std::vector<std::size_t> indeg(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        for (const auto& dep : modules[i].deps) {
            if (index.count(dep) != 0) {
                ++indeg[i];
            }
        }
    }
    std::vector<bool> placed(n, false);
    while (out.size() < n) {
        bool progressed = false;
        for (std::size_t i = 0; i < n && !progressed; ++i) {
            if (placed[i] || indeg[i] != 0) {
                continue;
            }
            placed[i] = true;
            out.push_back(i);
            for (std::size_t j = 0; j < n; ++j) {
                if (placed[j]) {
                    continue;
                }
                for (const auto& dep : modules[j].deps) {
                    if (dep == modules[i].name) {
                        --indeg[j];
                    }
                }
            }
            progressed = true;
        }
        if (!progressed) {
            return false;  // dependency cycle
        }
    }
    return true;
}

bool ModuleRollout::prepare_set_(const std::vector<RolloutModule>& modules) {
    prepared_.clear();  // one handover face per round (prepare sandbox is kept,
                        // artifacts do not accumulate across rounds)
    std::vector<std::size_t> order;
    if (!topological_order_(modules, order)) {
        errors_.push_back("cyclic dependency in module set");
        return false;
    }
    if (!preparer_) {
        preparer_ = std::make_unique<ScriptRuntime>(preparer_config_);
    }
    for (const std::size_t i : order) {
        const auto& m = modules[i];
        const ModuleSpec spec{m.name, m.version, m.deps};
        PreparedModule p = preparer_->prepare_module(spec, m.source);
        if (!p.ok()) {
            errors_.push_back("prepare " + m.name + ": " + p.error);
            return false;
        }
        prepared_.push_back(std::move(p));
    }
    return true;
}

bool ModuleRollout::prepare(std::vector<RolloutModule> modules,
                            const std::vector<std::string>& canary_keys,
                            CanaryParams params) {
    auto fail = [this](const std::string& why) {
        errors_.push_back(why);
        state_ = RolloutState::kFailed;
        return false;
    };
    // No restart while in flight (prepare artifacts and target-face state both
    // advance on a "one round, one pass" contract).
    if (state_ != RolloutState::kIdle && state_ != RolloutState::kFailed &&
        state_ != RolloutState::kPromoted &&
        state_ != RolloutState::kRolledBack) {
        return fail("rollout in flight (state " +
                    std::to_string(static_cast<int>(state_)) + ")");
    }
    if (modules.empty()) {
        return fail("empty module set");
    }
    if (entries_.empty()) {
        return fail("empty target set");
    }
    for (const auto& e : entries_) {
        if (e.target.rt == nullptr) {
            return fail(e.target.key + ": null runtime");
        }
    }
    if (canary_keys.empty()) {
        return fail("empty canary set");
    }
    for (const auto& key : canary_keys) {
        if (find_(key) == nullptr) {
            return fail("unknown canary target: " + key);
        }
    }
    for (std::size_t i = 0; i < modules.size(); ++i) {
        for (std::size_t j = i + 1; j < modules.size(); ++j) {
            if (modules[i].name == modules[j].name) {
                return fail("duplicate module in patch set: " + modules[i].name);
            }
        }
    }
    if (!prepare_set_(modules)) {
        return fail("prepare failed");
    }
    // Reset orchestration state between rounds (prepare sandbox and artifacts
    // are kept — already-prepared dependencies stay visible across rounds, same
    // accumulation discipline as the prepare face; prepared_ is this round's
    // handover face).
    for (auto& e : entries_) {
        e.canary = std::find(canary_keys.begin(), canary_keys.end(),
                             e.target.key) != canary_keys.end();
        e.commit_attempted = false;
        e.committed = false;
        e.rollback_attempted = false;
        e.canaries.clear();
        e.window_faults = 0;
        e.errors.clear();
    }
    params_ = params;
    state_ = RolloutState::kCanaryPending;
    return true;
}

ModuleRollout::Entry* ModuleRollout::find_(const std::string& key) {
    for (auto& e : entries_) {
        if (e.target.key == key) {
            return &e;
        }
    }
    return nullptr;
}

void ModuleRollout::begin_canaries_() {
    for (auto& e : entries_) {
        if (!e.canary || !e.committed) {
            continue;
        }
        e.canaries.clear();
        for (const auto& p : prepared_) {
            e.canaries.emplace_back(*e.target.rt, p.name, params_);
        }
        for (auto& c : e.canaries) {
            c.begin();
        }
    }
}

void ModuleRollout::evaluate_() {
    bool any_unhealthy = false;
    bool all_done = true;
    for (const auto& e : entries_) {
        if (!e.canary || !e.committed) {
            continue;
        }
        for (const auto& c : e.canaries) {
            if (c.finished() && !c.healthy()) {
                any_unhealthy = true;
            }
            if (!c.finished()) {
                all_done = false;
            }
        }
    }
    if (any_unhealthy) {
        // Any canary window judged bad = early failure (without waiting for the
        // other windows to fill) → switch to rolling back committed canary targets.
        state_ = RolloutState::kRollingBack;
        return;
    }
    if (all_done) {
        bool has_promote = false;
        for (const auto& e : entries_) {
            if (!e.canary && !e.commit_attempted) {
                has_promote = true;
                break;
            }
        }
        state_ = has_promote ? RolloutState::kPromoting : RolloutState::kPromoted;
    }
}

bool ModuleRollout::promote_all_attempted_() const {
    for (const auto& e : entries_) {
        if (!e.canary && !e.commit_attempted) {
            return false;
        }
    }
    return true;
}

bool ModuleRollout::rollback_all_attempted_() const {
    for (const auto& e : entries_) {
        if (e.canary && e.commit_attempted && !e.rollback_attempted) {
            return false;
        }
    }
    return true;
}

void ModuleRollout::commit_target(const std::string& key) {
    Entry* e = find_(key);
    if (e == nullptr) {
        errors_.push_back(key + ": unknown target");
        return;
    }
    if (state_ == RolloutState::kCanaryPending) {
        if (!e->canary || e->commit_attempted) {
            return;  // not a canary target / already delivered: no-op
        }
        e->commit_attempted = true;
        bool all = true;
        for (const auto& p : prepared_) {
            if (!e->target.rt->commit_module(p)) {
                e->errors.push_back("commit failed: " + p.name);
                all = false;
                break;  // stop at the first mid-way failure (later modules most
                        // likely depend on the failed one)
            }
        }
        e->committed = all;
        if (!all) {
            // Canary-face load failure = judged bad (same family of discipline
            // as the smoke / load gate).
            state_ = RolloutState::kRollingBack;
            return;
        }
        bool rest = false;
        for (const auto& o : entries_) {
            if (o.canary && !o.commit_attempted) {
                rest = true;
                break;
            }
        }
        if (!rest) {
            // All canary-face commits done → observation window T0 (each
            // target's window starts at its own runtime tick).
            begin_canaries_();
            state_ = RolloutState::kObserving;
        }
        return;
    }
    if (state_ == RolloutState::kPromoting) {
        if (e->canary || e->commit_attempted) {
            return;  // not a promote target / already delivered: no-op
        }
        e->commit_attempted = true;
        bool all = true;
        for (const auto& p : prepared_) {
            if (!e->target.rt->commit_module(p)) {
                e->errors.push_back("commit failed: " + p.name);
                all = false;
                break;
            }
        }
        e->committed = all;
        if (promote_all_attempted_()) {
            // The healthy verdict stands: a promote failure is a per-target
            // error (the target stays on its pre-patch version).
            state_ = RolloutState::kPromoted;
        }
    }
}

void ModuleRollout::observe_target(const std::string& key) {
    if (state_ != RolloutState::kObserving) {
        return;  // not the observing phase: no-op
    }
    Entry* e = find_(key);
    if (e == nullptr || !e->canary || !e->committed) {
        return;  // unknown / non-canary / undelivered target: no-op
    }
    for (auto& c : e->canaries) {
        c.tick();
    }
    e->window_faults = 0;
    for (const auto& c : e->canaries) {
        e->window_faults += c.window_faults();
    }
    evaluate_();
}

void ModuleRollout::rollback_target(const std::string& key) {
    if (state_ != RolloutState::kRollingBack) {
        return;  // not the rolling-back phase: no-op
    }
    Entry* e = find_(key);
    if (e == nullptr || !e->canary || !e->commit_attempted ||
        e->rollback_attempted) {
        return;  // unknown / non-canary / undelivered / already rolled back: no-op
    }
    e->rollback_attempted = true;
    // Roll back in reverse topological order (dependents first). No cold zone =
    // rollback refused (a newly installed module has nothing to revert to,
    // existing-face semantics), recorded as a per-target error.
    for (auto it = prepared_.rbegin(); it != prepared_.rend(); ++it) {
        if (!e->target.rt->rollback_module(it->name)) {
            e->errors.push_back("rollback failed: " + it->name);
        }
    }
    if (rollback_all_attempted_()) {
        state_ = RolloutState::kRolledBack;
    }
}

std::vector<std::string> ModuleRollout::pending_canary() const {
    std::vector<std::string> out;
    if (state_ != RolloutState::kCanaryPending) {
        return out;
    }
    for (const auto& e : entries_) {
        if (e.canary && !e.commit_attempted) {
            out.push_back(e.target.key);
        }
    }
    return out;
}

std::vector<std::string> ModuleRollout::pending_promote() const {
    std::vector<std::string> out;
    if (state_ != RolloutState::kPromoting) {
        return out;
    }
    for (const auto& e : entries_) {
        if (!e.canary && !e.commit_attempted) {
            out.push_back(e.target.key);
        }
    }
    return out;
}

std::vector<std::string> ModuleRollout::pending_rollback() const {
    std::vector<std::string> out;
    if (state_ != RolloutState::kRollingBack) {
        return out;
    }
    for (const auto& e : entries_) {
        if (e.canary && e.commit_attempted && !e.rollback_attempted) {
            out.push_back(e.target.key);
        }
    }
    return out;
}

std::vector<TargetStatus> ModuleRollout::statuses() const {
    std::vector<TargetStatus> out;
    out.reserve(entries_.size());
    for (const auto& e : entries_) {
        TargetStatus s;
        s.key = e.target.key;
        s.canary = e.canary;
        s.committed = e.committed;
        s.rolled_back = e.rollback_attempted;
        s.window_faults = e.window_faults;
        s.errors = e.errors;
        out.push_back(std::move(s));
    }
    return out;
}

}  // namespace apollo::script
