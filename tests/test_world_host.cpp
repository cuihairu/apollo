// WorldHost fixed-step semantics unit test (P0-1 deliverable verification).
//
// Coverage (contract clock-and-time §3 terms):
//   1. Default tick rate = 10Hz (contract/doc ruling, not 20Hz);
//   2. Fixed-step advance: tick numbers strictly monotonic across the total order, delta_seconds constant at the step size (not jittering with real intervals);
//   3. First frame doesn't advance (0 is an invalid sentinel, the first complete tick counts as 1);
//   4. Bounded catch-up: backlog within the run-cap is fully caught up;
//   5. Skipped ticks: backlog beyond the cap drops whole steps and counts dropped_ticks;
//   6. IWorldService initialize/tick/shutdown lifecycle and failure rollback;
//   7. ThreadAffinity (P0-1 execution-context annotation): bind/is_owner/check semantics.
//
// Time determinism: achieved by injecting a fake clock (manual advance of virtual time), no sleep, no flake.

#include "apollo/runtime/world_host.hpp"
#include "apollo/game/core/thread_affinity.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string_view>
#include <thread>
#include <vector>

#define TEST_ASSERT(cond, msg)                                                               \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            std::cerr << "FAIL: " << (msg) << " (" << __FILE__ << ":" << __LINE__ << ")"     \
                      << std::endl;                                                          \
            return false;                                                                    \
        }                                                                                    \
    } while (0)

namespace {

struct FakeClock {
    static std::chrono::steady_clock::time_point value;

    static std::chrono::steady_clock::time_point now() {
        return value;
    }

    static void advance(std::chrono::milliseconds ms) {
        value += ms;
    }

    static void reset() {
        value = {};
    }
};

std::chrono::steady_clock::time_point FakeClock::value{};

class CountingService final : public apollo::runtime::IWorldService {
public:
    std::string_view service_name() const override {
        return "CountingService";
    }

    bool initialize() override {
        ++initialize_count;
        return init_result;
    }

    void tick(const apollo::runtime::WorldTickContext& context) override {
        ++tick_count;
        last_index = context.tick_index;
        last_delta = context.delta_seconds;
    }

    void shutdown() override {
        ++shutdown_count;
    }

    std::int64_t initialize_count = 0;
    std::int64_t tick_count = 0;
    std::int64_t shutdown_count = 0;
    std::uint64_t last_index = 0;
    double last_delta = 0.0;
    bool init_result = true;
};

bool test_default_tick_rate_is_10hz() {
    FakeClock::reset();
    apollo::runtime::WorldHost host(apollo::runtime::WorldHost::kDefaultTickRate,
                                    &FakeClock::now);
    TEST_ASSERT(host.tick_rate() == 10,
                "WorldHost 默认 tick 率应为 10Hz（clock-and-time §3 与 term-contract §1.5 裁决）");
    return true;
}

bool test_first_tick_does_not_advance() {
    FakeClock::reset();
    apollo::runtime::WorldHost host(10, &FakeClock::now);
    auto service = std::make_shared<CountingService>();
    host.add_world_service(service);
    TEST_ASSERT(host.start(), "start 应成功");

    // First frame: only records the start point
    FakeClock::advance(std::chrono::milliseconds(10));
    host.tick();
    TEST_ASSERT(host.tick_context().tick_index == 0, "首帧不推进（0 为无效哨兵）");
    TEST_ASSERT(service->tick_count == 0, "首帧不调用 service");

    return true;
}

bool test_fixed_step_advance() {
    FakeClock::reset();
    apollo::runtime::WorldHost host(10, &FakeClock::now);
    auto service = std::make_shared<CountingService>();
    host.add_world_service(service);
    TEST_ASSERT(host.start(), "start 应成功");

    // First frame
    host.tick();

    // Cumulative 30ms is not enough to advance one step (100ms)
    FakeClock::advance(std::chrono::milliseconds(30));
    host.tick();
    TEST_ASSERT(host.tick_context().tick_index == 0, "30ms 不足一步，不应推进");

    // Another 30ms (cumulative 60ms) still not enough
    FakeClock::advance(std::chrono::milliseconds(30));
    host.tick();
    TEST_ASSERT(host.tick_context().tick_index == 0, "60ms 不足一步，不应推进");

    // Another 40ms (cumulative 100ms) -> advances 1 step
    FakeClock::advance(std::chrono::milliseconds(40));
    host.tick();
    TEST_ASSERT(host.tick_context().tick_index == 1, "累计满一步应推进，tick 号从 1 起");
    TEST_ASSERT(service->tick_count == 1, "service 收到 1 次 tick");
    TEST_ASSERT(service->last_delta == 0.1, "delta_seconds 应为固定步长 0.1s");

    // Another 200ms -> advances 2 steps (50ms remainder carried to the next round)
    FakeClock::advance(std::chrono::milliseconds(200));
    host.tick();
    TEST_ASSERT(host.tick_context().tick_index == 3, "200ms 应对应 2 步");
    TEST_ASSERT(service->tick_count == 3, "service 收到 3 次 tick");
    TEST_ASSERT(service->last_delta == 0.1, "delta_seconds 恒为固定步长");

    return true;
}

bool test_bounded_catch_up() {
    FakeClock::reset();
    apollo::runtime::WorldHost host(10, &FakeClock::now);
    auto service = std::make_shared<CountingService>();
    host.add_world_service(service);
    TEST_ASSERT(host.start(), "start 应成功");
    host.tick(); // First frame

    // Backlog 400ms (4 steps) still within the run-cap (5 steps) -> fully caught up
    FakeClock::advance(std::chrono::milliseconds(400));
    host.tick();
    TEST_ASSERT(host.tick_context().tick_index == 4, "400ms 积压应补齐 4 步");
    TEST_ASSERT(host.dropped_ticks() == 0, "未超上限不跳拍");

    return true;
}

bool test_drop_ticks_when_backlog_exceeds_catch_up_limit() {
    FakeClock::reset();
    apollo::runtime::WorldHost host(10, &FakeClock::now);
    auto service = std::make_shared<CountingService>();
    host.add_world_service(service);
    TEST_ASSERT(host.start(), "start 应成功");
    host.tick(); // First frame

    // Backlog 3000ms (30 steps >> cap 5 steps): at most 5 steps run this round, the rest are skipped
    FakeClock::advance(std::chrono::milliseconds(3000));
    host.tick();
    TEST_ASSERT(host.tick_context().tick_index == 5, "单次调用最多连跑 5 步");
    TEST_ASSERT(host.dropped_ticks() > 0, "超过上限应记录跳拍");
    TEST_ASSERT(service->tick_count == 5, "service 只收到 5 次 tick");

    // After clearing the remainder (less than one step) no further advance
    const auto after_drop = host.tick_context().tick_index;
    host.tick(); // No time elapsed
    TEST_ASSERT(host.tick_context().tick_index == after_drop, "无时间流逝不推进");

    return true;
}

bool test_service_failure_rolls_back() {
    FakeClock::reset();
    apollo::runtime::WorldHost host(10, &FakeClock::now);
    auto good = std::make_shared<CountingService>();
    auto bad = std::make_shared<CountingService>();
    bad->init_result = false;
    host.add_world_service(good);
    host.add_world_service(bad);

    TEST_ASSERT(!host.start(), "任一 service 初始化失败则 start 失败");
    TEST_ASSERT(!host.is_running(), "start 失败后不运行");
    TEST_ASSERT(good->shutdown_count == 1, "失败路径应回滚已初始化 service");

    return true;
}

bool test_stop_shuts_down_all_services() {
    FakeClock::reset();
    apollo::runtime::WorldHost host(10, &FakeClock::now);
    auto service = std::make_shared<CountingService>();
    host.add_world_service(service);
    TEST_ASSERT(host.start(), "start 应成功");
    host.stop();
    TEST_ASSERT(!host.is_running(), "stop 后不运行");
    TEST_ASSERT(service->shutdown_count == 1, "stop 应逆序 shutdown 全部 service");

    return true;
}

bool test_thread_affinity() {
    apollo::game::core::ThreadAffinity affinity;
    TEST_ASSERT(!affinity.is_bound(), "初始未绑定");

    affinity.bind();
    TEST_ASSERT(affinity.is_bound(), "bind 后已绑定");
    TEST_ASSERT(affinity.is_owner(), "绑定线程视角应为 owner");
    affinity.check(); // Should not trigger the assertion

    std::thread other([&] {
        TEST_ASSERT(!affinity.is_owner(), "其他线程视角不应是 owner");
        return true;
    });
    other.join();

    return true;
}

} // namespace

int main() {
    int passed = 0;
    int failed = 0;

    struct Case {
        const char* name;
        bool (*fn)();
    } cases[] = {
        {"default_tick_rate_is_10hz", test_default_tick_rate_is_10hz},
        {"first_tick_does_not_advance", test_first_tick_does_not_advance},
        {"fixed_step_advance", test_fixed_step_advance},
        {"bounded_catch_up", test_bounded_catch_up},
        {"drop_ticks_when_backlog_exceeds_catch_up_limit",
         test_drop_ticks_when_backlog_exceeds_catch_up_limit},
        {"service_failure_rolls_back", test_service_failure_rolls_back},
        {"stop_shuts_down_all_services", test_stop_shuts_down_all_services},
        {"thread_affinity", test_thread_affinity},
    };

    for (const auto& c : cases) {
        std::cout << "[ RUN  ] " << c.name << std::endl;
        if (c.fn()) {
            std::cout << "[  OK  ] " << c.name << std::endl;
            ++passed;
        } else {
            std::cout << "[ FAIL ] " << c.name << std::endl;
            ++failed;
        }
    }

    std::cout << "WorldHostTests: " << passed << " passed, " << failed << " failed" << std::endl;
    return failed == 0 ? 0 : 1;
}