// Order/notification reliable acceptance and persistent to-do tests (todo L63
// batch 16) + order transaction-domain tests (L64 batch 17).
//
// Contract surface:
//  1. acceptance idempotency + line-format validation (reject '|'/'\n'/order id 0/
//     player 0; a resend does not rebuild);
//  2. "receipt confirmed != delivery complete" (still pending after accept);
//  3. journal restart recovery (pending + tombstone + acceptance order; compaction
//     keeps one line per order);
//  4. a corrupt journal throws explicitly (no silent partial replay);
//  5. re-resolve Base on every attempt (migration/upgrade changing ownership routes
//     the ticket to its new home immediately, resolver_calls == attempt count) +
//     completion records the owning generation;
//  6. suspended without a Base is not lost (delivered once offline/unreachable
//     recovers);
//  7. exponential backoff (1000->2000->4000... cap 60000) + per-tick budget;
//  8. a channel resend does not reset delivery progress;
//  9. Base unique activation/write authority: a later arrival supersedes an earlier
//     one (concurrent login), only the current generation may release, the
//     generation high-water mark does not regress across restart, offline
//     activation registers immediately (without touching the session surface);
// 10. fulfillment transaction: order validation (reject unaccepted orders / payload
//     double-check / unique write authority at the same address and generation) +
//     atomic durable commit of rewards and dedup credentials (notification
//     duplicate/out-of-order/receipt-loss/redelivery converge to a single grant;
//     the crash window is filled in by open() replay).

#include "apollo/game/orders/base_authority.hpp"
#include "apollo/game/orders/order_delivery.hpp"
#include "apollo/game/orders/order_fulfillment.hpp"
#include "apollo/game/orders/order_store.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
namespace orders = apollo::game::orders;

static int failures = 0;
static int checks = 0;

#define TEST_ASSERT(cond)                                                    \
    do {                                                                     \
        ++checks;                                                            \
        if (!(cond)) {                                                       \
            ++failures;                                                      \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);     \
        }                                                                    \
    } while (0)

static fs::path kRoot;

static std::string journal_for(const char* name) {
    return (kRoot / name).string();
}

// ---- 1. acceptance idempotency + validation ----
static void case_accept_validates_and_dedups() {
    orders::OrderStore store(journal_for("accept.journal"));
    TEST_ASSERT(store.open());
    auto r = store.accept(1001, 77, R"({"item":"gem","qty":3})", 1000);
    TEST_ASSERT(r.accepted && !r.duplicate);
    TEST_ASSERT(store.pending_count() == 1 && store.total_count() == 1);
    // Channel resend of the same order id: idempotency hit, no rebuild and no
    // field is reset.
    TEST_ASSERT(store.accept(1001, 999, "OTHER", 1100).duplicate);
    TEST_ASSERT(store.total_count() == 1);
    TEST_ASSERT(store.find(1001)->payload == R"({"item":"gem","qty":3})");
    TEST_ASSERT(store.find(1001)->player_id == 77);
    TEST_ASSERT(store.find(1001)->received_ms == 1000);
    // Line-format / identity-surface rejections.
    TEST_ASSERT(!store.accept(1002, 88, "a|b", 1200).accepted);
    TEST_ASSERT(!store.accept(1003, 88, "a\nb", 1300).accepted);
    TEST_ASSERT(!store.accept(0, 88, "x", 1400).accepted);
    TEST_ASSERT(!store.accept(1004, 0, "x", 1500).accepted);
    TEST_ASSERT(store.pending_count() == 1 && store.total_count() == 1);
}

// ---- 2. restart recovery + compaction ----
static void case_restart_recovers_pending_and_tombstones() {
    const std::string path = journal_for("restart.journal");
    {
        orders::OrderStore a(path);
        TEST_ASSERT(a.open());
        TEST_ASSERT(a.accept(1, 10, "p1", 10).accepted);
        TEST_ASSERT(a.accept(2, 11, "p2", 20).accepted);
        TEST_ASSERT(a.accept(3, 12, "p3", 30).accepted);
        TEST_ASSERT(a.mark_delivered(2, 4, 40));
        TEST_ASSERT(a.pending_count() == 2 && a.delivered_count() == 1);
    }  // Process exits (simulating a crash restart)
    {
        orders::OrderStore b(path);
        TEST_ASSERT(b.open());
        TEST_ASSERT(b.total_count() == 3);
        TEST_ASSERT(b.pending_count() == 2 && b.delivered_count() == 1);
        const auto p = b.pending();
        TEST_ASSERT(p.size() == 2 && p[0].order_id == 1 && p[1].order_id == 3);
        TEST_ASSERT(b.find(2)->delivered());
        TEST_ASSERT(b.find(2)->delivered_base_generation == 4);
        TEST_ASSERT(b.find(2)->delivered_ms == 40);
        // A delivered tombstone stays idempotent across restart: a resend does
        // not resurrect it.
        TEST_ASSERT(b.accept(2, 11, "p2-retry", 50).duplicate);
        TEST_ASSERT(b.find(2)->payload == "p2");
        TEST_ASSERT(b.accept(4, 13, "p4", 60).accepted);
        TEST_ASSERT(b.total_count() == 4);
        // open() compaction: one line per order (3 orders compacted + the new one
        // appended = 4 lines)
        std::ifstream in(path);
        int lines = 0;
        for (std::string line; std::getline(in, line);) {
            ++lines;
        }
        TEST_ASSERT(lines == 4);
        // After compaction, acceptance order still follows the original order.
        const auto p2 = b.pending();
        TEST_ASSERT(p2.size() == 3);
        TEST_ASSERT(p2[0].order_id == 1 && p2[1].order_id == 3 && p2[2].order_id == 4);
    }
}

// ---- 3/5. receipt confirmed != delivery complete; completion records the owning
// generation ----
static void case_receipt_is_not_delivery_and_records_generation() {
    orders::OrderStore store(journal_for("delivery.journal"));
    TEST_ASSERT(store.open());
    TEST_ASSERT(store.accept(50, 21, "buy-gem", 1000).accepted);
    // After the acceptance receipt the order is still pending: delivery is not
    // complete.
    TEST_ASSERT(store.pending_count() == 1);
    TEST_ASSERT(store.delivered_count() == 0);
    TEST_ASSERT(!store.find(50)->delivered());
    TEST_ASSERT(store.find(50)->delivered_base_generation == 0);

    orders::BaseResolver resolver = [](std::uint64_t) {
        return orders::BaseEndpoint{"base-7:8001", 3};
    };
    std::string seen_address;
    std::string seen_payload;
    orders::DeliveryChannel channel =
        [&](const orders::OrderRecord& r, const orders::BaseEndpoint& b) {
            seen_address = b.address;
            seen_payload = r.payload;
            return true;
        };
    orders::OrderDelivery driver(store, resolver, channel);
    const auto stats = driver.tick(1001);
    TEST_ASSERT(stats.processed == 1 && stats.delivered == 1 && stats.deferred == 0);
    TEST_ASSERT(seen_address == "base-7:8001");
    TEST_ASSERT(seen_payload == "buy-gem");
    TEST_ASSERT(store.pending_count() == 0 && store.delivered_count() == 1);
    TEST_ASSERT(store.find(50)->delivered_base_generation == 3);
    TEST_ASSERT(store.find(50)->delivered_ms == 1001);
    TEST_ASSERT(driver.attempts(50) == 0);  // Success records no failure
    TEST_ASSERT(driver.last_error(50) == nullptr);
    TEST_ASSERT(driver.resolver_calls() == 1);
    // A delivered order no longer enters the pending queue (and does not trigger
    // resolution either).
    const auto second = driver.tick(1002);
    TEST_ASSERT(second.processed == 0 && second.delivered == 0);
    TEST_ASSERT(driver.resolver_calls() == 1);
}

// ---- 6. hold without a Base, deliver after the player returns ----
static void case_holds_without_base_then_recovers() {
    orders::OrderStore store(journal_for("nobase.journal"));
    TEST_ASSERT(store.open());
    TEST_ASSERT(store.accept(60, 31, "skin", 1000).accepted);
    std::optional<orders::BaseEndpoint> current;  // Player offline / migrating
    orders::BaseResolver resolver = [&](std::uint64_t) { return current; };
    int channel_calls = 0;
    orders::DeliveryChannel channel =
        [&](const orders::OrderRecord&, const orders::BaseEndpoint&) {
            ++channel_calls;
            return true;
        };
    orders::DeliveryConfig cfg;
    cfg.initial_backoff_ms = 1000;
    orders::OrderDelivery driver(store, resolver, channel, cfg);

    const auto s1 = driver.tick(2000);
    TEST_ASSERT(s1.processed == 1 && s1.delivered == 0 && s1.deferred == 1);
    TEST_ASSERT(channel_calls == 0);  // No Base: no channel send
    TEST_ASSERT(store.pending_count() == 1);  // Pending item is not lost
    TEST_ASSERT(driver.attempts(60) == 1);
    TEST_ASSERT(driver.last_error(60) != nullptr);
    TEST_ASSERT(*driver.last_error(60) == "no current base");

    const auto s2 = driver.tick(2500);  // Backoff not elapsed: no send
    TEST_ASSERT(s2.processed == 0);
    TEST_ASSERT(driver.attempts(60) == 1);

    current = orders::BaseEndpoint{"base-9:8002", 5};  // Player is back
    const auto s3 = driver.tick(3000);
    TEST_ASSERT(s3.delivered == 1 && s3.deferred == 0);
    TEST_ASSERT(channel_calls == 1);
    TEST_ASSERT(store.pending_count() == 0);
    TEST_ASSERT(store.find(60)->delivered_base_generation == 5);
    TEST_ASSERT(driver.resolver_calls() == 2);
}

// ---- 5. re-resolve on every attempt: migration/upgrade changing ownership routes
// the ticket to its new home on the next tick ----
static void case_re_resolves_base_every_attempt() {
    orders::OrderStore store(journal_for("migrate.journal"));
    TEST_ASSERT(store.open());
    TEST_ASSERT(store.accept(70, 41, "topup", 1000).accepted);

    std::vector<std::string> seen;  // Address seen at each channel call
    std::string endpoint = "base-A:9001";
    std::uint64_t gen = 1;
    bool channel_ok = false;
    orders::BaseResolver resolver = [&](std::uint64_t) {
        return orders::BaseEndpoint{endpoint, gen};
    };
    orders::DeliveryChannel channel =
        [&](const orders::OrderRecord&, const orders::BaseEndpoint& b) {
            seen.push_back(b.address);
            return channel_ok;
        };
    orders::DeliveryConfig cfg;
    cfg.initial_backoff_ms = 1000;
    orders::OrderDelivery driver(store, resolver, channel, cfg);

    driver.tick(2000);  // base-A rejects
    TEST_ASSERT(seen.size() == 1 && seen[0] == "base-A:9001");
    TEST_ASSERT(driver.attempts(70) == 1);
    TEST_ASSERT(store.pending_count() == 1);  // Not finished: must not fake completion

    endpoint = "base-B:9002";  // Migration/upgrade: ownership moves to base-B, gen +1
    gen = 2;
    driver.tick(3000);  // base-B still rejects (driver does not cache the old address)
    TEST_ASSERT(seen.size() == 2 && seen[1] == "base-B:9002");
    TEST_ASSERT(driver.attempts(70) == 2);
    TEST_ASSERT(driver.resolver_calls() == 2);  // Attempt count == resolve count

    channel_ok = true;
    driver.tick(5000);  // base-B completes
    TEST_ASSERT(store.pending_count() == 0);
    TEST_ASSERT(store.find(70)->delivered_base_generation == 2);
    TEST_ASSERT(store.find(70)->delivered_ms == 5000);
    TEST_ASSERT(driver.attempts(70) == 0);  // Success clears the counter
    TEST_ASSERT(driver.last_error(70) == nullptr);
}

// ---- 7. exponential backoff schedule + per-tick budget ----
static void case_backoff_schedule_and_tick_budget() {
    orders::OrderStore store(journal_for("backoff.journal"));
    TEST_ASSERT(store.open());
    for (int i = 0; i < 4; ++i) {
        TEST_ASSERT(store.accept(100 + i, 10 + i, "p", 0).accepted);
    }
    orders::BaseResolver resolver = [](std::uint64_t) {
        return orders::BaseEndpoint{"base-x:1", 1};
    };
    orders::DeliveryChannel channel =
        [](const orders::OrderRecord&, const orders::BaseEndpoint&) {
            return false;  // Channel keeps rejecting
        };
    orders::DeliveryConfig cfg;
    cfg.initial_backoff_ms = 1000;
    cfg.max_backoff_ms = 60000;
    cfg.max_attempts_per_tick = 2;
    orders::OrderDelivery driver(store, resolver, channel, cfg);

    // Backoff schedule: 1000->2000->4000->...->32000->64000, capped at 60000
    TEST_ASSERT(driver.backoff_for(0) == 1000);
    TEST_ASSERT(driver.backoff_for(1) == 1000);
    TEST_ASSERT(driver.backoff_for(2) == 2000);
    TEST_ASSERT(driver.backoff_for(3) == 4000);
    TEST_ASSERT(driver.backoff_for(4) == 8000);
    TEST_ASSERT(driver.backoff_for(5) == 16000);
    TEST_ASSERT(driver.backoff_for(6) == 32000);
    TEST_ASSERT(driver.backoff_for(7) == 60000);
    TEST_ASSERT(driver.backoff_for(50) == 60000);

    // Per-tick budget of 2: the 4 pending orders advance over two ticks (the first
    // 2 in acceptance order go first)
    const auto s1 = driver.tick(1000);
    TEST_ASSERT(s1.processed == 2 && s1.delivered == 0 && s1.deferred == 2);
    TEST_ASSERT(store.pending_count() == 4);
    const auto s2 = driver.tick(2000);
    TEST_ASSERT(s2.processed == 2);
    TEST_ASSERT(driver.attempts(100) == 2 && driver.attempts(101) == 2);
    TEST_ASSERT(driver.attempts(102) == 0 && driver.attempts(103) == 0);

    // While the head of the queue is backing off, the budget goes to the tail: a
    // pending order is not starved just because the head is in backoff
    driver.tick(3000);  // 100/101 not due yet; the budget reaches 102/103
    TEST_ASSERT(driver.attempts(100) == 2 && driver.attempts(101) == 2);
    TEST_ASSERT(driver.attempts(102) == 1 && driver.attempts(103) == 1);

    // Live backoff cadence for head order 100: +1000 -> +2000 -> +4000 -> +8000
    // -> +16000 -> +32000 -> capped at 60000
    driver.tick(5000);
    TEST_ASSERT(driver.attempts(100) == 3);
    driver.tick(9000);
    TEST_ASSERT(driver.attempts(100) == 4);
    driver.tick(17000);
    TEST_ASSERT(driver.attempts(100) == 5);
    driver.tick(33000);
    TEST_ASSERT(driver.attempts(100) == 6);
    driver.tick(65000);
    TEST_ASSERT(driver.attempts(100) == 7);
    driver.tick(125000);
    TEST_ASSERT(driver.attempts(100) == 8);
    TEST_ASSERT(store.pending_count() == 4);  // Persistent failures: pending is never lost
}

// ---- 8. a channel resend does not reset delivery progress ----
static void case_duplicate_notification_keeps_retry_progress() {
    orders::OrderStore store(journal_for("dup.journal"));
    TEST_ASSERT(store.open());
    TEST_ASSERT(store.accept(80, 51, "topup-80", 1000).accepted);
    std::optional<orders::BaseEndpoint> none;  // No current Base
    orders::BaseResolver resolver = [&](std::uint64_t) { return none; };
    orders::DeliveryChannel channel =
        [](const orders::OrderRecord&, const orders::BaseEndpoint&) {
            return true;
        };
    orders::DeliveryConfig cfg;
    cfg.initial_backoff_ms = 1000;
    orders::OrderDelivery driver(store, resolver, channel, cfg);

    driver.tick(2000);  // No Base: backoff 1000 -> next attempt at 3000
    TEST_ASSERT(driver.attempts(80) == 1);
    // Channel resend of the same order id: idempotency hit; delivery progress
    // (backoff / failure count / payload) stays untouched.
    TEST_ASSERT(store.accept(80, 51, "topup-80-dup", 2500).duplicate);
    TEST_ASSERT(store.find(80)->received_ms == 1000);
    TEST_ASSERT(store.find(80)->payload == "topup-80");
    TEST_ASSERT(store.pending_count() == 1);
    const auto s = driver.tick(2600);  // Backoff not elapsed: no send
    TEST_ASSERT(s.processed == 0);
    TEST_ASSERT(driver.attempts(80) == 1);
    driver.tick(3000);  // Due: retry with the original progress
    TEST_ASSERT(driver.attempts(80) == 2);
    TEST_ASSERT(driver.last_error(80) != nullptr);
    TEST_ASSERT(*driver.last_error(80) == "no current base");
}

// ---- 4. a corrupt journal throws explicitly ----
static void case_corrupt_journal_is_fatal() {
    const std::string path = journal_for("corrupt.journal");
    {
        orders::OrderStore a(path);
        TEST_ASSERT(a.open());
        TEST_ASSERT(a.accept(1, 1, "ok", 1).accepted);
    }
    {  // Append a line of garbage (simulating a bad disk write / truncation)
        std::ofstream out(path, std::ios::app | std::ios::binary);
        out << "garbage-without-pipes\n";
        out.flush();
    }
    bool threw = false;
    try {
        orders::OrderStore b(path);
        (void)b.open();
    } catch (const std::runtime_error& e) {
        threw = std::string(e.what()).find("order journal corrupt") != std::string::npos;
    }
    TEST_ASSERT(threw);  // No silent partial replay of the pending list
}

// ---- 9. Base unique activation / write-authority registration (concurrent login
// and offline activation) ----
static void case_authority_activate_supersede_and_release() {
    orders::BaseAuthorityRegistry auth(journal_for("authority.journal"));
    TEST_ASSERT(auth.open());
    const auto a1 = auth.activate(10, "base-A:9001", 1000);
    TEST_ASSERT(a1.generation == 1 && a1.address == "base-A:9001");
    auto cur = auth.resolve(10);
    TEST_ASSERT(cur && cur->address == "base-A:9001" && cur->generation == 1);
    // Concurrent login: the later Base supersedes the earlier one, generation +1
    const auto a2 = auth.activate(10, "base-B:9002", 2000);
    TEST_ASSERT(a2.generation == 2);
    cur = auth.resolve(10);
    TEST_ASSERT(cur && cur->address == "base-B:9002" && cur->generation == 2);
    // Offline activation: different players register independently, with no
    // session-surface involvement
    const auto b1 = auth.activate(20, "base-C:9003", 3000);
    TEST_ASSERT(b1.generation == 1);
    TEST_ASSERT(auth.holder_count() == 2);
    // Late release from the superseded old Base: invalid, does not touch the new
    // owner
    TEST_ASSERT(!auth.release(10, 1));
    TEST_ASSERT(auth.resolve(10)->generation == 2);
    TEST_ASSERT(auth.release(10, 2));  // Current generation may release
    TEST_ASSERT(!auth.resolve(10));
    TEST_ASSERT(auth.holder_count() == 1);
    // Empty identity / empty address rejected (no generation consumed)
    TEST_ASSERT(auth.activate(0, "x", 1).generation == 0);
    TEST_ASSERT(auth.activate(30, "", 1).generation == 0);
    TEST_ASSERT(auth.holder_count() == 1);
    // Re-releasing the same generation after release: invalid (double insurance)
    TEST_ASSERT(!auth.release(10, 2));
}

// ---- 9b. generation high-water mark does not regress across restart (interface /
// storage restart) ----
static void case_authority_generation_survives_restart() {
    const std::string path = journal_for("authority-restart.journal");
    {
        orders::BaseAuthorityRegistry a(path);
        TEST_ASSERT(a.open());
        TEST_ASSERT(a.activate(10, "base-A:1", 1000).generation == 1);
        TEST_ASSERT(a.activate(10, "base-B:1", 2000).generation == 2);
        TEST_ASSERT(a.activate(20, "base-C:1", 3000).generation == 1);
        TEST_ASSERT(a.release(20, 1));  // Release event is durable
    }
    {
        orders::BaseAuthorityRegistry b(path);
        TEST_ASSERT(b.open());
        const auto cur = b.resolve(10);
        TEST_ASSERT(cur && cur->address == "base-B:1" && cur->generation == 2);
        TEST_ASSERT(!b.resolve(20));  // Replayed release event: no owner
        const auto a3 = b.activate(10, "base-D:1", 5000);
        TEST_ASSERT(a3.generation == 3);  // High-water does not regress (no stale
                                          // generation after restart)
        const auto b2 = b.activate(20, "base-E:1", 6000);
        TEST_ASSERT(b2.generation == 2);  // Release does not lower the high-water
    }
}

// ---- 10. fulfillment transaction: grant + dedup credentials (notification
// duplicate / out-of-order) ----
static void case_fulfillment_grants_and_dedups() {
    orders::OrderStore store(journal_for("fulfill.journal"));
    TEST_ASSERT(store.open());
    TEST_ASSERT(store.accept(7001, 50, "gem-7001", 1).accepted);
    TEST_ASSERT(store.accept(7002, 50, "gem-7002", 2).accepted);
    orders::BaseAuthorityRegistry auth(journal_for("fulfill-auth.journal"));
    TEST_ASSERT(auth.open());
    TEST_ASSERT(auth.activate(50, "base-X:1", 1).generation == 1);
    orders::OrderFulfillment fx(store, journal_for("fulfill-cred.journal"),
                                [&](std::uint64_t p) { return auth.resolve(p); });
    std::vector<std::uint64_t> applied;
    TEST_ASSERT(fx.open([&](const orders::OrderRecord& r) { applied.push_back(r.order_id); }));

    const orders::BaseEndpoint ep{"base-X:1", 1};
    const auto r1 = fx.fulfill(7001, ep, 2000);
    TEST_ASSERT(r1.granted && !r1.duplicate && !r1.rejected);
    TEST_ASSERT(applied.size() == 1 && applied[0] == 7001);
    TEST_ASSERT(fx.has_credential(7001) && fx.credential_count() == 1);
    // Notification duplicate: the same order delivered again -> idempotent
    // short-circuit, no second grant
    const auto r2 = fx.fulfill(7001, ep, 2100);
    TEST_ASSERT(r2.granted && r2.duplicate && !r2.rejected);
    TEST_ASSERT(applied.size() == 1);
    // Out-of-order: a later-accepted order fulfills first; independent
    // transactions do not affect each other
    const auto r3 = fx.fulfill(7002, ep, 2200);
    TEST_ASSERT(r3.granted && !r3.duplicate && !r3.rejected);
    TEST_ASSERT(applied.size() == 2 && applied[1] == 7002);
    TEST_ASSERT(fx.credential_count() == 2);
}

// ---- 10b. order validation + Base unique write authority (late fulfillment from
// migration / concurrent login is rejected) ----
static void case_fulfillment_validates_order_and_write_authority() {
    orders::OrderStore store(journal_for("fulfill-validate.journal"));
    TEST_ASSERT(store.open());
    TEST_ASSERT(store.accept(7101, 60, "skin-7101", 1).accepted);
    TEST_ASSERT(store.accept(7102, 61, "skin-7102", 2).accepted);
    orders::BaseAuthorityRegistry auth(journal_for("fulfill-validate-auth.journal"));
    TEST_ASSERT(auth.open());
    TEST_ASSERT(auth.activate(60, "base-Y:1", 1).generation == 1);
    orders::OrderFulfillment fx(store, journal_for("fulfill-validate-cred.journal"),
                                [&](std::uint64_t p) { return auth.resolve(p); });
    std::vector<std::uint64_t> applied;
    TEST_ASSERT(fx.open([&](const orders::OrderRecord& r) { applied.push_back(r.order_id); }));

    const orders::BaseEndpoint ep{"base-Y:1", 1};
    // Unaccepted order id rejected (a forged order ships nothing)
    const auto r0 = fx.fulfill(9999, ep, 100);
    TEST_ASSERT(r0.rejected && r0.reason == "unknown order");
    // Player 61 has no owner (offline / directory lost): rejected
    const auto r1 = fx.fulfill(7102, ep, 100);
    TEST_ASSERT(r1.rejected && r1.reason == "no write authority");
    // Migration / concurrent login: authority moves to base-Z gen2, so a late
    // fulfillment from the old Base (gen1) is rejected
    TEST_ASSERT(auth.activate(60, "base-Z:2", 2).generation == 2);
    const orders::BaseEndpoint stale{"base-Y:1", 1};
    const auto r2 = fx.fulfill(7101, stale, 100);
    TEST_ASSERT(r2.rejected && r2.reason == "stale write authority");
    TEST_ASSERT(applied.empty());
    // Fulfillment via the new owner (gen2) succeeds
    const auto r3 = fx.fulfill(7101, orders::BaseEndpoint{"base-Z:2", 2}, 100);
    TEST_ASSERT(r3.granted && !r3.rejected);
    TEST_ASSERT(applied.size() == 1 && applied[0] == 7101);
}

// ---- 10c. crash-window replay fills the gap (receipt loss / interface-storage
// restart) ----
static void case_fulfillment_replay_covers_crash_window_and_restart() {
    const std::string cred = journal_for("fulfill-replay-cred.journal");
    {
        orders::OrderStore store(journal_for("fulfill-replay.journal"));
        TEST_ASSERT(store.open());
        TEST_ASSERT(store.accept(8001, 70, "box-8001", 1).accepted);
        orders::BaseAuthorityRegistry auth(journal_for("fulfill-replay-auth.journal"));
        TEST_ASSERT(auth.open());
        TEST_ASSERT(auth.activate(70, "base-W:1", 1).generation == 1);
        orders::OrderFulfillment fx(store, cred, [&](std::uint64_t p) { return auth.resolve(p); });
        std::vector<std::uint64_t> applied;
        TEST_ASSERT(fx.open([&](const orders::OrderRecord& r) { applied.push_back(r.order_id); }));
        TEST_ASSERT(fx.fulfill(8001, orders::BaseEndpoint{"base-W:1", 1}, 1000).granted);
        TEST_ASSERT(applied.size() == 1);
    }  // Process exits (credential accounted for)
    {
        // New instance recovery: replay should re-run apply, and the credential
        // idempotently short-circuits a redelivery
        orders::OrderStore store(journal_for("fulfill-replay.journal"));
        TEST_ASSERT(store.open());
        TEST_ASSERT(store.accept(8001, 70, "box-8001", 1).duplicate);
        orders::BaseAuthorityRegistry auth(journal_for("fulfill-replay-auth.journal"));
        TEST_ASSERT(auth.open());
        TEST_ASSERT(auth.activate(70, "base-W:1", 1).generation == 2);  // Reactivation
                                                                        // after restart
                                                                        // (new generation)
        orders::OrderFulfillment fx(store, cred, [&](std::uint64_t p) { return auth.resolve(p); });
        std::vector<std::uint64_t> reapplied;
        TEST_ASSERT(fx.open([&](const orders::OrderRecord& r) { reapplied.push_back(r.order_id); }));
        TEST_ASSERT(reapplied.size() == 1 && reapplied[0] == 8001);  // Replay fills the gap
        // Receipt lost / redelivered: idempotent short-circuit, apply not repeated.
        const auto r = fx.fulfill(8001, orders::BaseEndpoint{"base-W:1", 2}, 2000);
        TEST_ASSERT(r.granted && r.duplicate && !r.rejected);
        TEST_ASSERT(reapplied.size() == 1);
        // A new order after restart ships as usual
        TEST_ASSERT(store.accept(8002, 70, "box-8002", 2).accepted);
        const auto r2 = fx.fulfill(8002, orders::BaseEndpoint{"base-W:1", 2}, 2100);
        TEST_ASSERT(r2.granted && !r2.duplicate);
        TEST_ASSERT(reapplied.size() == 2 && reapplied[1] == 8002);
    }
}

// ---- 10d. full-chain integration: delivery -> fulfillment -> accounting (late
// fulfillment from the pre-migration old Base is rejected; the new generation is
// recorded) ----
static void case_delivery_to_fulfillment_loop_with_migration() {
    orders::OrderStore store(journal_for("loop.journal"));
    TEST_ASSERT(store.open());
    TEST_ASSERT(store.accept(9001, 80, "topup-9001", 1).accepted);
    orders::BaseAuthorityRegistry auth(journal_for("loop-auth.journal"));
    TEST_ASSERT(auth.open());
    TEST_ASSERT(auth.activate(80, "base-A:1", 1).generation == 1);
    TEST_ASSERT(auth.activate(80, "base-B:1", 60).generation == 2);  // Migration: B takes over
    orders::OrderFulfillment fx(store, journal_for("loop-cred.journal"),
                                [&](std::uint64_t p) { return auth.resolve(p); });
    std::vector<std::uint64_t> applied;
    orders::OrderFulfillment::RewardApply apply =
        [&](const orders::OrderRecord& r) { applied.push_back(r.order_id); };
    TEST_ASSERT(fx.open(apply));

    // The delivery driver uses a "lagging route" (simulating a route directory that
    // has not refreshed): it still points at the old base-A.
    std::optional<orders::BaseEndpoint> route = orders::BaseEndpoint{"base-A:1", 1};
    std::vector<std::string> rejections;
    std::int64_t channel_now = 0;
    orders::DeliveryChannel channel =
        [&](const orders::OrderRecord& r, const orders::BaseEndpoint& b) {
            const auto res = fx.fulfill(r.order_id, b, channel_now);
            if (res.rejected) {
                rejections.push_back(res.reason);
                return false;
            }
            return res.granted;
        };
    orders::DeliveryConfig cfg;
    cfg.initial_backoff_ms = 1000;
    orders::OrderDelivery driver(store, [&](std::uint64_t) { return route; },
                                 channel, cfg);

    channel_now = 1000;
    driver.tick(1000);  // Late fulfillment from the old Base: the transaction layer
                        // rejects it (write authority mismatch)
    TEST_ASSERT(store.pending_count() == 1);  // No fake completion
    TEST_ASSERT(rejections.size() == 1 && rejections[0] == "stale write authority");
    TEST_ASSERT(applied.empty());
    TEST_ASSERT(driver.attempts(9001) == 1);

    route = auth.resolve(80);  // Route refreshed to the true authority (base-B/gen2)
    channel_now = 3000;
    const auto s = driver.tick(3000);
    TEST_ASSERT(s.delivered == 1 && s.deferred == 0);
    TEST_ASSERT(store.pending_count() == 0);
    TEST_ASSERT(store.find(9001)->delivered_base_generation == 2);  // New generation recorded
    TEST_ASSERT(applied.size() == 1 && applied[0] == 9001);
    TEST_ASSERT(driver.attempts(9001) == 0);  // Failure count cleared after success
    TEST_ASSERT(driver.resolver_calls() == 2);  // Re-resolved per attempt (no caching)
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // Keep FAIL lines before a crash (abort
                                               // does not flush buffers)
    kRoot = fs::path("/tmp") /
            ("apollo-orders-tests-" + std::to_string(::getpid()));
    fs::remove_all(kRoot);
    fs::create_directories(kRoot);  // Create explicitly (the temp dir is not auto-made)

    case_accept_validates_and_dedups();
    case_restart_recovers_pending_and_tombstones();
    case_receipt_is_not_delivery_and_records_generation();
    case_holds_without_base_then_recovers();
    case_re_resolves_base_every_attempt();
    case_backoff_schedule_and_tick_budget();
    case_duplicate_notification_keeps_retry_progress();
    case_corrupt_journal_is_fatal();
    case_authority_activate_supersede_and_release();
    case_authority_generation_survives_restart();
    case_fulfillment_grants_and_dedups();
    case_fulfillment_validates_order_and_write_authority();
    case_fulfillment_replay_covers_crash_window_and_restart();
    case_delivery_to_fulfillment_loop_with_migration();

    fs::remove_all(kRoot);
    std::printf("orders tests: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
