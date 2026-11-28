// §3.2 Phase C canary implementation — observation-window countdown + per-module
// fault window queries. Everything goes through ScriptRuntime's public face
// (current_tick / module_faults_since); this file does not touch Lua state.

#include "apollo/script/module_canary.hpp"

#include "apollo/script/script_runtime.hpp"

namespace apollo::script {

ModuleCanary::ModuleCanary(ScriptRuntime& rt, std::string module, CanaryParams params)
    : rt_(rt), module_(std::move(module)), params_(params) {}

void ModuleCanary::begin() {
    begin_tick_ = rt_.current_tick();
    ticks_left_ = params_.observe_ticks;
    begun_ = true;
    finished_ = false;
}

void ModuleCanary::tick() {
    if (!begun_ || finished_) {
        return;
    }
    if (params_.observe_ticks > 0) {
        --ticks_left_;
    }
    // Early failure: mark bad immediately when over the threshold, without
    // waiting for the window to fill (§3.2 "over threshold → revert to the old
    // table snapshot").
    if (window_faults() > params_.fault_threshold) {
        finished_ = true;
        return;
    }
    if (ticks_left_ == 0) {
        finished_ = true;
    }
}

bool ModuleCanary::healthy() const {
    return finished_ && window_faults() <= params_.fault_threshold;
}

std::uint64_t ModuleCanary::window_faults() const {
    if (!begun_) {
        return 0;
    }
    return rt_.module_faults_since(module_, begin_tick_);
}

}  // namespace apollo::script
