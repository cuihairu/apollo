// Minimal unit-test set for MetricRegistry (P3-3 batch B).
//
// Coverage (this batch's contract; see the design notes in the header of
// modules/core/metrics/include):
//   1. Counter: monotonic-only semantics, batched increment(n), correctness of
//      concurrent fetch_add;
//   2. Gauge: the add/store dual channel;
//   3. Registration idempotence and reference stability: the same key returns
//      the same reference and values survive repeated lookups;
//   4. Label canonicalization: key order does not affect identity
//      ({a,b} ≡ {b,a});
//   5. Type separation: same-named counter/gauge never bleed into each other;
//   6. snapshot: correct values, stable ordering (deterministic output),
//      labels carried along;
//   7. The global instance() singleton is usable and independent of local
//      instances;
//   8. Histogram: le bucket placement (boundary values fall into their own
//      bucket), sum/count, cumulative bucket snapshot, registration semantics
//      (same key same reference / bounds fixed at first creation / cross-type
//      separation), concurrent observe.

#include "apollo/core/metrics/metric_registry.h"

#include <cmath>
#include <cstdint>
#include <iostream>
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

using apollo::core::metrics::Counter;
using apollo::core::metrics::Gauge;
using apollo::core::metrics::Histogram;
using apollo::core::metrics::Labels;
using apollo::core::metrics::MetricRegistry;

bool test_counter_semantics() {
    MetricRegistry reg;
    Counter& c = reg.counter("script_fault_total", {{"module", "login"}, {"kind", "fault"}});
    TEST_ASSERT(c.load() == 0, "新计数器从 0 起");
    c.increment();
    c.increment();
    c.increment(5);
    TEST_ASSERT(c.load() == 7, "increment(1)+increment(1)+increment(5) = 7");
    return true;
}

bool test_counter_concurrent_increments() {
    MetricRegistry reg;
    Counter& c = reg.counter("concurrent_total");
    constexpr int kThreads = 8;
    constexpr std::uint64_t kPerThread = 100000;
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&c] {
            for (std::uint64_t n = 0; n < kPerThread; ++n) {
                c.increment();
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    TEST_ASSERT(c.load() == kThreads * kPerThread, "8 线程 × 10 万次自增无丢失");
    return true;
}

bool test_gauge_semantics() {
    MetricRegistry reg;
    Gauge& g = reg.gauge("scene_entity_count", {{"scene", "1"}});
    TEST_ASSERT(g.load() == 0, "新仪表从 0 起");
    g.add(100);
    g.add(-30);
    TEST_ASSERT(g.load() == 70, "add 正负可增减");
    g.store(1000);
    TEST_ASSERT(g.load() == 1000, "store 覆写（心跳版本号类整存）");
    return true;
}

bool test_registration_idempotent_and_reference_stable() {
    MetricRegistry reg;
    Counter& first = reg.counter("lookup_total", {{"op", "q"}});
    first.increment(3);
    Counter& second = reg.counter("lookup_total", {{"op", "q"}});
    TEST_ASSERT(&first == &second, "同键返回同引用");
    TEST_ASSERT(second.load() == 3, "重复查找不重置值");
    second.increment(2);
    TEST_ASSERT(first.load() == 5, "引用互通（同一存储）");
    return true;
}

bool test_label_order_canonicalized() {
    MetricRegistry reg;
    Counter& a = reg.counter("k_total", {{"b", "2"}, {"a", "1"}});
    a.increment(9);
    Counter& b = reg.counter("k_total", {{"a", "1"}, {"b", "2"}});
    TEST_ASSERT(&a == &b, "标签键序不影响同一性");
    TEST_ASSERT(b.load() == 9, "规范化命中同一存储");
    return true;
}

bool test_counter_gauge_type_separation() {
    MetricRegistry reg;
    Counter& c = reg.counter("dup_total");
    Gauge& g = reg.gauge("dup_total");
    c.increment(4);
    g.store(11);
    TEST_ASSERT(c.load() == 4 && g.load() == 11, "同名 counter/gauge 分居互不串");
    return true;
}

bool test_snapshot_sorted_and_complete() {
    MetricRegistry reg;
    reg.gauge("scene_entity_count", {{"scene", "2"}}).store(20);
    reg.gauge("scene_entity_count", {{"scene", "1"}}).store(10);
    reg.counter("script_fault_total", {{"module", "login"}, {"kind", "fault"}}).increment(3);
    reg.counter("script_fault_total", {{"module", "battle"}, {"kind", "budget"}}).increment(1);

    const auto snap = reg.snapshot();
    TEST_ASSERT(snap.size() == 4, "快照全量");
    // Stable order: name ascending; for the same name, labels in dictionary order
    TEST_ASSERT(snap[0].name == "scene_entity_count" &&
                    snap[0].labels == Labels({{"scene", "1"}}) &&
                    snap[0].gauge_value == 10,
                "gauge 同名按标签序");
    TEST_ASSERT(snap[1].name == "scene_entity_count" && snap[1].gauge_value == 20,
                "gauge 第二行");
    TEST_ASSERT(snap[2].name == "script_fault_total" &&
                    snap[2].labels == Labels({{"kind", "budget"}, {"module", "battle"}}) &&
                    snap[2].counter_value == 1 && snap[2].is_counter,
                "counter 标签规范序（budget < fault）");
    TEST_ASSERT(snap[3].labels == Labels({{"kind", "fault"}, {"module", "login"}}) &&
                    snap[3].counter_value == 3,
                "counter 第二行");

    // Two snapshots match bit for bit (deterministic output — exporter text can be regression-diffed)
    const auto snap2 = reg.snapshot();
    TEST_ASSERT(snap.size() == snap2.size(), "两次快照等长");
    bool identical = true;
    for (std::size_t i = 0; i < snap.size(); ++i) {
        identical = identical && snap[i].name == snap2[i].name &&
                    snap[i].labels == snap2[i].labels &&
                    snap[i].is_counter == snap2[i].is_counter &&
                    snap[i].counter_value == snap2[i].counter_value &&
                    snap[i].gauge_value == snap2[i].gauge_value;
    }
    TEST_ASSERT(identical, "快照确定性");
    return true;
}

bool test_global_instance_usable() {
    Counter& c = MetricRegistry::instance().counter("metrics_test_global_total");
    c.increment(1);
    const auto before = c.load();
    TEST_ASSERT(before >= 1, "进程级单例可用");
    // The singleton and local instances are independent: incrementing a same-named
    // local counter must not change the singleton's value
    MetricRegistry local;
    local.counter("metrics_test_global_total").increment(100);
    TEST_ASSERT(c.load() == before, "局部实例不污染单例");
    return true;
}

bool test_counter_advance_to_absolute() {
    // Absolute-value atomic → Counter advance (owning wiring: the link/egress
    // monotonic atomic reads out an absolute value; a plain increment would
    // count the base amount twice)
    MetricRegistry reg;
    Counter& c = reg.counter("advance_test_total");
    std::uint64_t last = 0;
    apollo::core::metrics::counter_advance_to(c, last, 10);
    TEST_ASSERT(c.load() == 10 && last == 10, "首拍 0→10 全额推进");
    apollo::core::metrics::counter_advance_to(c, last, 15);
    TEST_ASSERT(c.load() == 15 && last == 15, "次拍只推增量");
    apollo::core::metrics::counter_advance_to(c, last, 15);
    TEST_ASSERT(c.load() == 15, "同读数零推进");
    apollo::core::metrics::counter_advance_to(c, last, 12);
    TEST_ASSERT(c.load() == 15 && last == 15, "回退读数不推进（防御兜底）");
    return true;
}

bool test_histogram_bucket_placement() {
    MetricRegistry reg;
    Histogram& h = reg.histogram("frame_ms", {}, {1.0, 2.0, 5.0});
    h.observe(0.5);  // → le=1
    h.observe(1.0);  // boundary value falls into its own bucket (le means <=)
    h.observe(2.5);  // → le=5
    h.observe(100);  // beyond all bounds → +Inf tail bucket
    const auto snap = reg.snapshot();
    TEST_ASSERT(snap.size() == 1 && snap[0].is_histogram, "直方图入快照");
    const auto& s = snap[0];
    TEST_ASSERT(s.histogram_bounds.size() == 3, "bounds 不含尾桶");
    // Cumulative promotion: le=1 → 2 (0.5, 1.0); le=2 → 2; le=5 → 3; +Inf → 4
    TEST_ASSERT(s.histogram_buckets == (std::vector<std::uint64_t>{2, 2, 3, 4}),
                "累计升档（边界值归当档）");
    TEST_ASSERT(s.histogram_count == 4, "count 全量");
    TEST_ASSERT(s.histogram_buckets.back() == s.histogram_count,
                "尾桶=全量（口径自洽）");
    return true;
}

bool test_histogram_sum_count() {
    MetricRegistry reg;
    Histogram& h = reg.histogram("sum_ms", {}, {10.0});
    h.observe(3.0);
    h.observe(7.0);
    h.observe(50.0);
    const auto snap = reg.snapshot();
    TEST_ASSERT(std::abs(snap[0].histogram_sum - 60.0) < 1e-9, "sum 全量");
    TEST_ASSERT(snap[0].histogram_count == 3, "count 全量");
    // Cumulative: le=10 → 2; +Inf → 3
    TEST_ASSERT(snap[0].histogram_buckets == (std::vector<std::uint64_t>{2, 3}),
                "累计两档");
    return true;
}

bool test_histogram_registration_semantics() {
    MetricRegistry reg;
    Histogram& a = reg.histogram("h_ms", {{"op", "q"}}, {1.0, 2.0});
    a.observe(0.5);
    Histogram& b = reg.histogram("h_ms", {{"op", "q"}}, {5.0, 10.0, 20.0});
    TEST_ASSERT(&a == &b, "同键同引用（引用稳定性）");
    TEST_ASSERT(a.bounds().size() == 2, "bounds 首建生效（后报忽略）");
    TEST_ASSERT(b.bucket(0) == 1, "重复查找不重置值");
    // Cross-type separation (same stance as counter/gauge)
    reg.counter("h_ms").increment(2);
    const auto snap = reg.snapshot();
    TEST_ASSERT(snap.size() == 2, "histogram/counter 分居两行");
    TEST_ASSERT(snap[0].is_counter && snap[0].counter_value == 2,
                "counter 行独立");
    TEST_ASSERT(snap[1].is_histogram && snap[1].histogram_count == 1,
                "histogram 行独立");
    return true;
}

bool test_histogram_concurrent_observe() {
    MetricRegistry reg;
    Histogram& h = reg.histogram("conc_ms", {}, {100.0});
    constexpr int kThreads = 4;
    constexpr std::uint64_t kPerThread = 50000;
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&h] {
            for (std::uint64_t n = 0; n < kPerThread; ++n) {
                h.observe(1.0);
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    const auto snap = reg.snapshot();
    TEST_ASSERT(snap[0].histogram_count == kThreads * kPerThread,
                "并发 observe 无丢失");
    // observe(1.0) all lands in le=100; summing whole FP values stays exact
    TEST_ASSERT(snap[0].histogram_buckets ==
                    (std::vector<std::uint64_t>{kThreads * kPerThread,
                                                kThreads * kPerThread}),
                "桶计数=count");
    TEST_ASSERT(std::abs(snap[0].histogram_sum -
                         static_cast<double>(kThreads * kPerThread)) < 1e-9,
                "并发 sum 无丢失");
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
        {"counter_semantics", test_counter_semantics},
        {"counter_concurrent_increments", test_counter_concurrent_increments},
        {"gauge_semantics", test_gauge_semantics},
        {"registration_idempotent_and_reference_stable",
         test_registration_idempotent_and_reference_stable},
        {"label_order_canonicalized", test_label_order_canonicalized},
        {"counter_gauge_type_separation", test_counter_gauge_type_separation},
        {"snapshot_sorted_and_complete", test_snapshot_sorted_and_complete},
        {"global_instance_usable", test_global_instance_usable},
        {"counter_advance_to_absolute", test_counter_advance_to_absolute},
        {"histogram_bucket_placement", test_histogram_bucket_placement},
        {"histogram_sum_count", test_histogram_sum_count},
        {"histogram_registration_semantics", test_histogram_registration_semantics},
        {"histogram_concurrent_observe", test_histogram_concurrent_observe},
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

    std::cout << "MetricsTests: " << passed << " passed, " << failed << " failed" << std::endl;
    return failed == 0 ? 0 : 1;
}
