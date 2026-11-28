// QosManager/TokenBucket regression tests (audit P1#9 fix, 2026-11-12).
// (1) consume(timeoutMs=0) spun forever on refill+yield when tokens were short
//   (the RateLimiter::acquire default path hit this) -> 0 now means fail immediately;
//   (2) cleanupExpired treated a steady_clock nanosecond count as milliseconds when
//   building a time_point -> TTLs never expired -> store milliseconds throughout.
// Incidental fixes (the dormant tree had never been compiled, so these surfaced at
// once): qos.h was missing the channel.h include, referenced a nonexistent enum
// value, locked a non-mutable mutex in a const method, and TokenBucket::setRate
// locked a nonexistent member.
// P2: retry re-queuing did not restore pendingMessages -> getNext underflowed the
// count on a second pop; acquire returned available() >= permits and falsely
// reported failure right after the last batch was consumed.
#include "apollo/ipc/qos.h"
#include <chrono>
#include <iostream>
#include <thread>

namespace {

using apollo::ipc::TokenBucket;
using apollo::ipc::QosManager;
using apollo::ipc::QosPolicy;
using apollo::ipc::RateLimiter;
using apollo::ipc::Reliability;

#define TEST_ASSERT(cond, msg) \
    do { if (!(cond)) { std::cerr << "FAIL: " << msg << " (" << __FILE__ << ":" << __LINE__ << ")" << std::endl; return false; } } while (0)

// audit P1#9 livelock: with rate=0 the bucket never refills, so consuming an
// empty bucket with timeoutMs=0 must fail immediately and return false. The old
// implementation spun forever (this test hung before the fix and was killed by timeout).
bool test_consume_zero_timeout_fails_immediately() {
    TokenBucket bucket(0, 1);
    const auto t0 = std::chrono::steady_clock::now();
    TEST_ASSERT(bucket.consume(1, 0), "first consume from full bucket");
    TEST_ASSERT(!bucket.consume(1, 0), "second consume fails immediately (no spin)");
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    TEST_ASSERT(elapsed < 2000, "fail path returns promptly");
    return true;
}

// RateLimiter::acquire default timeoutMs=0 path (the audit trigger) plus return
// value truthfulness: after successfully consuming the last tokens,
// available()==0 < permits, and the old implementation falsely reported failure.
bool test_acquire_default_path_and_truthfulness() {
    auto limiter = RateLimiter::create(RateLimiter::Algorithm::TokenBucket, 1000, 1);

    // Consuming the last remaining token must report true (the old
    // available() >= permits check reported false).
    TEST_ASSERT(limiter->acquire(1), "acquire last permit reports success");

    // Default timeoutMs=0: an empty bucket must fail immediately (even with
    // rate > 0 it should not spin while waiting).
    const auto t0 = std::chrono::steady_clock::now();
    TEST_ASSERT(!limiter->acquire(), "default acquire on empty bucket fails immediately");
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    TEST_ASSERT(elapsed < 2000, "default acquire does not spin");
    return true;
}

// Regression for the blocking path with timeoutMs > 0: at rate=1000/s a missing
// token is replenished in about 1ms. The generous upper bound only guards against
// a hang; it does not assert scheduler speed.
bool test_consume_with_timeout_waits_for_refill() {
    TokenBucket bucket(1000, 1);
    TEST_ASSERT(bucket.consume(1, 0), "initial token");

    const auto t0 = std::chrono::steady_clock::now();
    TEST_ASSERT(bucket.consume(1, 500), "refill within timeout");
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    TEST_ASSERT(elapsed < 5000, "bounded wait");

    // Timeout expiry path: a rate=0 bucket never refills, so any bounded wait
    // must eventually fail rather than hang.
    TokenBucket dead(0, 1);
    dead.consume(1, 0);
    TEST_ASSERT(!dead.consume(1, 100), "timeout expiry fails");

    // An over-burst request cannot be satisfied within the timeout (burst=1 can
    // only ever refill to 1): it must fail rather than hang.
    TokenBucket small(1000, 1);
    small.reset();
    TEST_ASSERT(!small.consume(3, 100), "over-burst request times out");
    return true;
}

// audit P1#9 time units: a message with ttlMs=50 must be removed by
// cleanupExpired after 50ms. The old implementation built a time_point from a
// nanosecond count as if it were milliseconds -> sendTime ~30,000 years in the
// future -> never cleaned.
bool test_ttl_expiry_actually_expires() {
    QosManager mgr;
    QosPolicy qos;
    qos.reliability = Reliability::AtLeastOnce;  // Enters pendingAck_
    qos.ttlMs = 50;

    TEST_ASSERT(mgr.send({1, 2, 3}, qos), "send");
    TEST_ASSERT(mgr.cleanupExpired() == 0, "not expired immediately after send");

    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    TEST_ASSERT(mgr.cleanupExpired() == 1, "expired after ttl");
    TEST_ASSERT(mgr.getStats().timeoutMessages == 1, "timeout stat counted");
    TEST_ASSERT(mgr.cleanupExpired() == 0, "idempotent second sweep");

    // ttlMs=0 means unlimited: never expires.
    QosPolicy forever;
    forever.reliability = Reliability::AtLeastOnce;
    forever.ttlMs = 0;
    TEST_ASSERT(mgr.send({4}, forever), "send ttl=0");
    TEST_ASSERT(mgr.cleanupExpired() == 0, "ttl=0 never expires");
    return true;
}

// audit P2: retry re-queued a message without restoring pendingMessages, so the
// count underflowed when getNext popped it a second time.
bool test_retry_requeue_keeps_pending_stats() {
    QosManager mgr;
    QosPolicy qos;
    qos.reliability = Reliability::AtLeastOnce;

    TEST_ASSERT(mgr.send({1}, qos), "send");
    TEST_ASSERT(mgr.getStats().pendingMessages == 1, "pending 1 after send");

    apollo::ipc::PrioritizedMessage first{};
    TEST_ASSERT(mgr.getNext(first), "get first");
    TEST_ASSERT(mgr.getStats().pendingMessages == 0, "pending 0 after pop");

    TEST_ASSERT(mgr.retry(first.sequence), "retry re-queues");
    TEST_ASSERT(mgr.getStats().pendingMessages == 1, "re-queue restored count (old: no increment)");

    apollo::ipc::PrioritizedMessage again{};
    TEST_ASSERT(mgr.getNext(again), "get retried");
    TEST_ASSERT(again.sequence == first.sequence, "same message");
    TEST_ASSERT(mgr.getStats().pendingMessages == 0, "pending 0, never underflowed");
    TEST_ASSERT(!mgr.hasPending(), "drained");
    TEST_ASSERT(mgr.getStats().retriedMessages == 1, "retry stat counted");
    return true;
}

} // namespace

int main() {
    int passed = 0, total = 0;
    auto run = [&](const char* name, bool (*fn)()) {
        std::cout << "== " << name << " ==" << std::endl;
        ++total;
        if (fn()) { ++passed; std::cout << "  PASSED" << std::endl; }
    };
    run("test_consume_zero_timeout_fails_immediately", test_consume_zero_timeout_fails_immediately);
    run("test_acquire_default_path_and_truthfulness", test_acquire_default_path_and_truthfulness);
    run("test_consume_with_timeout_waits_for_refill", test_consume_with_timeout_waits_for_refill);
    run("test_ttl_expiry_actually_expires", test_ttl_expiry_actually_expires);
    run("test_retry_requeue_keeps_pending_stats", test_retry_requeue_keeps_pending_stats);
    std::cout << "=== Results: " << passed << "/" << total << " passed ===" << std::endl;
    return (passed == total) ? 0 : 1;
}
