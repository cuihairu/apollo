// Cell acceptance-surface batch test (P3-2 batch B / ADR-015(a)/016/017; moved to the M1 acceptance seam in 2b-iii):
//   Acceptance queue unit surface (FIFO / full-cap rejection / two-level watermark hysteresis). Kernel-level
//   acceptance decisions (maintenance gate / tick-boundary drain / full-cap rejection) and malformed intents
//   are tested directly against the execution kernel host by cell_app_tests (after slice 3 removed the embedded
//   kernel, WorldApp no longer hosts the simulation domain); wire reply surfaces (2101/2001/deferred 929)
//   belong to world_m1_link_tests (assertions over a real M1 link).
// Directly compiled, same convention as scene_tests (no GTest; plain asserts with a summary in main);
#include "world_app/acceptance_queue.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;

#define TEST_ASSERT(cond, msg)                                                    \
    do {                                                                          \
        if (!(cond)) {                                                            \
            std::cout << "FAIL: " << (msg) << " (" << #cond << ") at "            \
                      << __LINE__ << std::endl;                                   \
            ++g_failures;                                                         \
            return false;                                                         \
        }                                                                         \
    } while (0)

using world_app::AcceptanceQueue;
using world_app::IntentEnvelope;
namespace protocol = apollo::protocol;

// ---------- Acceptance queue unit surface ----------

bool test_queue_fifo_order_and_drain() {
    AcceptanceQueue queue;
    for (std::uint64_t id = 1; id <= 3; ++id) {
        IntentEnvelope intent;
        intent.type = protocol::MessageType::CELL_CREATE_ENTITY;
        intent.frame = {static_cast<std::uint8_t>(id)};
        intent.session_id = id;
        TEST_ASSERT(queue.push(std::move(intent)).accepted, "push accepted");
    }
    TEST_ASSERT(queue.size() == 3, "size after three pushes");
    for (std::uint64_t id = 1; id <= 3; ++id) {
        auto intent = queue.try_pop();
        TEST_ASSERT(intent.has_value(), "pop has value");
        TEST_ASSERT(intent->session_id == id, "fifo order");
    }
    TEST_ASSERT(!queue.try_pop().has_value(), "empty after drain");
    return true;
}

bool test_queue_cap_rejects_new_keeps_old() {
    // ADR-016: full-cap rejection does not drop old entries — already-queued entries are kept, newcomers are rejected and counted
    AcceptanceQueue queue(/*cap=*/4, /*high_watermark=*/4);
    for (int i = 0; i < 6; ++i) {
        IntentEnvelope intent;
        intent.session_id = static_cast<std::uint64_t>(i);
        TEST_ASSERT(queue.push(std::move(intent)).accepted == (i < 4), "cap boundary");
    }
    TEST_ASSERT(queue.size() == 4, "size capped");
    TEST_ASSERT(queue.rejected_count() == 2, "two rejections counted");
    auto oldest = queue.try_pop();
    TEST_ASSERT(oldest.has_value() && oldest->session_id == 0, "oldest kept");
    return true;
}

bool test_queue_high_watermark_hysteresis() {
    // ADR-016 two-level watermark: report only once when crossed, re-arm after falling back
    AcceptanceQueue queue(/*cap=*/8, /*high_watermark=*/5);
    for (int i = 0; i < 4; ++i) {
        IntentEnvelope intent;
        TEST_ASSERT(queue.push(std::move(intent)).accepted, "below watermark accepted");
    }
    {
        IntentEnvelope intent;
        auto result = queue.push(std::move(intent));
        TEST_ASSERT(result.accepted && result.high_watermark, "crossing push reports watermark");
    }
    for (int i = 0; i < 3; ++i) {
        IntentEnvelope intent;
        auto result = queue.push(std::move(intent));
        TEST_ASSERT(result.accepted && !result.high_watermark, "no repeat report while high");
    }
    // Falling back: re-arm after dropping below the watermark
    while (queue.size() > 4) {
        (void)queue.try_pop();
    }
    {
        IntentEnvelope intent;
        auto result = queue.push(std::move(intent));
        TEST_ASSERT(result.accepted && result.high_watermark, "re-armed after fall below");
    }
    return true;
}

} // namespace

int main() {
    struct Case {
        const char* name;
        bool (*fn)();
    };
    const Case cases[] = {
        {"queue_fifo_order_and_drain", test_queue_fifo_order_and_drain},
        {"queue_cap_rejects_new_keeps_old", test_queue_cap_rejects_new_keeps_old},
        {"queue_high_watermark_hysteresis", test_queue_high_watermark_hysteresis},
    };
    for (const auto& c : cases) {
        const int before = g_failures;
        const bool ok = c.fn();
        const bool passed = ok && g_failures == before;
        std::cout << (passed ? "[ PASS ] " : "[ FAIL ] ") << c.name << std::endl;
    }
    if (g_failures > 0) {
        std::cout << g_failures << " assertion(s) failed" << std::endl;
        return 1;
    }
    std::cout << "all cell acceptance tests passed" << std::endl;
    return 0;
}
