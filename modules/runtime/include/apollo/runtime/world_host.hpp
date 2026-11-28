#pragma once

#include "apollo/runtime/application_host.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

namespace apollo::runtime {

struct WorldTickContext {
    std::uint64_t tick_index = 0;
    double delta_seconds = 0.0;
    std::chrono::steady_clock::time_point now{};
};

class IWorldService {
public:
    virtual ~IWorldService() = default;

    virtual std::string_view service_name() const = 0;
    virtual bool initialize() = 0;
    virtual void tick(const WorldTickContext& context) = 0;
    virtual void shutdown() = 0;
};

// World host: fixed-step, total-order advancement (clock-and-time §3 contract).
//
// Design contract (docs/zh/design/clock-and-time.md §3 and term-contract §1.5):
// - Fixed 100ms step (10Hz) by default, matching BW DEFAULT_GAME_UPDATE_HERTZ=10 /
//   KBE gameUpdateHertz=10;
// - Bounded catch-up: a single tick() call runs at most kCatchUpMaxSteps steps to
//   make up backlog; beyond that, skip beats + warn + count dropped_ticks;
// - Tick numbers are monotonic within a process, reset to zero on restart, with 0
//   reserved as the "not started/invalid" sentinel; the first complete tick is 1.
//
// The time source is injectable (now_fn constructor argument) for deterministic
// unit tests; steady_clock by default.
class WorldHost final : public IHostedService {
public:
    using NowFn = std::chrono::steady_clock::time_point (*)();

    // Contract/docs terms: 10Hz (clock-and-time §3, same shape as BW/KBE); the
    // configuration readiness point is P3-1
    static constexpr std::uint32_t kDefaultTickRate = 10;

    explicit WorldHost(std::uint32_t tick_rate_hz = kDefaultTickRate,
                       NowFn now_fn = &std::chrono::steady_clock::now);

    std::string_view service_name() const override;
    bool start() override;
    void stop() override;
    bool is_running() const override;
    void tick() override;

    void set_tick_rate(std::uint32_t tick_rate_hz);
    std::uint32_t tick_rate() const;

    void add_world_service(std::shared_ptr<IWorldService> service);

    const WorldTickContext& tick_context() const;
    std::size_t world_service_count() const;

    // Skipped-beat counter (complete tick steps discarded because bounded catch-up
    // could not absorb them)
    std::uint64_t dropped_ticks() const;

private:
    // Bounded catch-up limit (5 steps at 10Hz = a 500ms backlog budget);
    // configuration readiness point: P3-1 configuration unification batch wiring core::config
    static constexpr std::size_t kCatchUpMaxSteps = 5;

    void advance_one_tick(std::chrono::steady_clock::time_point now);

    std::vector<std::shared_ptr<IWorldService>> world_services_;
    WorldTickContext tick_context_{};
    std::chrono::steady_clock::time_point last_tick_time_{};
    std::uint32_t tick_rate_hz_ = 10;
    double accumulated_seconds_ = 0.0;
    std::uint64_t dropped_ticks_ = 0;
    bool warned_ = false;
    bool running_ = false;
    // First-frame flag: an explicit boolean rather than a time_point==0 check (with
    // an injected clock, the epoch-0 instant is a valid input, and "not started" must
    // be distinguishable from "exactly at epoch"; reset by start())
    bool tick_started_ = false;
    NowFn now_fn_ = nullptr;
};

} // namespace apollo::runtime
