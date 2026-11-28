#include "apollo/runtime/world_host.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>

namespace apollo::runtime {

WorldHost::WorldHost(std::uint32_t tick_rate_hz, NowFn now_fn)
    : now_fn_(now_fn != nullptr ? now_fn : &std::chrono::steady_clock::now) {
    set_tick_rate(tick_rate_hz);
}

std::string_view WorldHost::service_name() const {
    return "WorldHost";
}

bool WorldHost::start() {
    tick_context_ = {};
    last_tick_time_ = {};
    accumulated_seconds_ = 0.0;
    dropped_ticks_ = 0;
    warned_ = false;
    tick_started_ = false;

    for (const auto& service : world_services_) {
        if (!service || !service->initialize()) {
            for (auto it = world_services_.rbegin(); it != world_services_.rend(); ++it) {
                if (*it) {
                    (*it)->shutdown();
                }
            }
            running_ = false;
            return false;
        }
    }

    running_ = true;
    return true;
}

void WorldHost::stop() {
    if (!running_) {
        return;
    }

    running_ = false;
    for (auto it = world_services_.rbegin(); it != world_services_.rend(); ++it) {
        if (*it) {
            (*it)->shutdown();
        }
    }
}

bool WorldHost::is_running() const {
    return running_;
}

// Fixed-step driver: accumulate real elapsed time and advance by steps; run at most
// kCatchUpMaxSteps steps consecutively, and skip beats if the backlog still exceeds
// the limit (discard whole steps, accumulate dropped_ticks_, and warn). Tick numbers
// start at 1 (0 is the invalid sentinel).
void WorldHost::tick() {
    if (!running_ || now_fn_ == nullptr) {
        return;
    }

    const auto now = now_fn_();
    if (!tick_started_) {
        // First frame: record the origin only, no advancement (clock-and-time §3: the
        // first complete tick counts as 1)
        tick_started_ = true;
        last_tick_time_ = now;
        accumulated_seconds_ = 0.0;
        return;
    }

    const double elapsed = std::chrono::duration<double>(now - last_tick_time_).count();
    last_tick_time_ = now;
    accumulated_seconds_ += elapsed;

    const double step_seconds = 1.0 / static_cast<double>(tick_rate_hz_);
    // 1ulp tolerance: keep clock jitter from producing 1ulp-level deviation at step
    // boundaries (the 0.1s step is not exactly representable as a double)
    constexpr double kEpsilon = 1e-9;

    std::size_t run_steps = 0;
    while (accumulated_seconds_ + kEpsilon >= step_seconds && run_steps < kCatchUpMaxSteps) {
        accumulated_seconds_ -= step_seconds;
        advance_one_tick(now);
        ++run_steps;
    }

    if (accumulated_seconds_ + kEpsilon >= step_seconds) {
        // Backlog beyond the bounded catch-up limit: skip beats. Discard the surplus
        // whole steps, keeping whatever remainder is less than one step.
        // +kEpsilon: corrects the 1ulp-level downward truncation of the double whole-step
        // division (trunc may land 1 short when the true quotient is exactly integral)
        const std::uint64_t dropped = static_cast<std::uint64_t>(
                                           (accumulated_seconds_ - step_seconds + kEpsilon) /
                                           step_seconds) +
                                      1;
        accumulated_seconds_ = std::fmod(accumulated_seconds_, step_seconds);
        // The fmod remainder must semantically be < step, but in double representation
        // it may sit just below step (within <1ulp): treat that as a zero remainder to
        // avoid the next no-elapsed-time call being misjudged as a full step by the
        // tolerance (a "ghost step").
        if (step_seconds - accumulated_seconds_ < kEpsilon) {
            accumulated_seconds_ = 0.0;
        }
        dropped_ticks_ += dropped;
        if (!warned_) {
            std::cerr << "[WorldHost] falling behind: dropping " << dropped
                      << " tick(s) (backlog exceeds catch-up limit " << kCatchUpMaxSteps
                      << " steps); subsequent drops counted in dropped_ticks()" << std::endl;
            warned_ = true;
        }
    }
}

void WorldHost::advance_one_tick(std::chrono::steady_clock::time_point now) {
    tick_context_.tick_index += 1;
    tick_context_.now = now;
    tick_context_.delta_seconds = 1.0 / static_cast<double>(tick_rate_hz_);

    for (const auto& service : world_services_) {
        if (service) {
            service->tick(tick_context_);
        }
    }
}

void WorldHost::set_tick_rate(std::uint32_t tick_rate_hz) {
    tick_rate_hz_ = std::max(tick_rate_hz, 1U);
}

std::uint32_t WorldHost::tick_rate() const {
    return tick_rate_hz_;
}

void WorldHost::add_world_service(std::shared_ptr<IWorldService> service) {
    if (service) {
        world_services_.push_back(std::move(service));
    }
}

const WorldTickContext& WorldHost::tick_context() const {
    return tick_context_;
}

std::size_t WorldHost::world_service_count() const {
    return world_services_.size();
}

std::uint64_t WorldHost::dropped_ticks() const {
    return dropped_ticks_;
}

} // namespace apollo::runtime