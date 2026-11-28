// GameConnection facade tests (net-abstraction.md §2/§3/§4 L2+L3).
//
// Coverage:
//   - Session state mapping (kHandshaking→kActive→kClosed; kResuming recovery window)
//   - Four-channel queues (§4.1): movement latest-value-only / attributes tiered trim /
//     events reject when full / control independent budget
//   - Three return codes (§2): kAccepted / kTrimmedLow / kBackPressured
//   - Scene-thread dispatch (§3 threading model): pump only enqueues; drain_inbound executes
//   - Resuming (§2/§3): missing_seq range / TTL expiry / no recovery after peer restart
//   - Backpressure (§4.2): ring watermark behavior table for ok/soft/hard/cut
//   - Disconnect
//
// Use a loopback transport pair: A sends, B receives, to verify the facade session semantics.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "apollo/net/gameconnection/gameconnection.hpp"
#include "apollo/net/link/dispatcher.hpp"
#include "apollo/net/link/interserver_link.hpp"
#include "apollo/net/link/route_table.hpp"
#include "apollo/net/link/transport.hpp"
#include "apollo/net/link/watermark.hpp"

using namespace apollo::net::gameconnection;
using apollo::net::link::Dispatcher;
using apollo::net::link::InterServerLink;
using apollo::net::link::LinkConfig;
using apollo::net::link::LinkDownReason;
using apollo::net::link::make_loopback_pair;
using apollo::net::link::RouteTable;
using apollo::net::link::SendClass;

namespace {

LinkConfig make_config(const char* name, std::uint64_t route_version,
                       std::uint64_t epoch = 1) {
    LinkConfig cfg;
    cfg.self_name = name;
    cfg.route_version = route_version;
    cfg.authority_epoch = epoch;
    return cfg;
}

RouteTable make_table() {
    RouteTable t;
    t.add({901, "test.echo", "P2P", "control", "internal", "native"});
    t.add({902, "test.drop", "P2P", "control", "internal", "native"});
    return t;
}

// Receiver recorder (handlers are executed by the owning thread in drain_inbound())
struct RxLog {
    std::vector<std::string> got;
    Dispatcher::Handler handler() {
        return [this](std::uint16_t id, const std::uint8_t* data, std::size_t size) {
            std::string s(reinterpret_cast<const char*>(data), size);
            got.push_back(std::to_string(id) + ":" + s);
        };
    }
};

// Complete the handshake and pump both sides
bool up_both(GameConnection& a, GameConnection& b, std::uint64_t start) {
    for (std::uint64_t t = start; t < start + 200; t += 10) {
        a.pump(t);
        b.pump(t);
    }
    return a.state() == SessionState::kActive && b.state() == SessionState::kActive;
}

// Pump both sides N rounds and dispatch on both ends (scene-thread dispatch semantics: handlers run in drain)
void pump_rounds(GameConnection& a, GameConnection& b, std::uint64_t start, int rounds) {
    for (int i = 0; i < rounds; ++i) {
        a.pump(start + i);
        b.pump(start + i);
    }
    a.drain_inbound();
    b.drain_inbound();
}

}  // namespace

// ── Session state ──────────────────────────────────────────────

TEST(GameConnection, InitialStateClosed) {
    GameConnection a(make_config("a", 1));
    EXPECT_EQ(a.state(), SessionState::kClosed);
}

TEST(GameConnection, HandshakeToActive) {
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1));
    GameConnection b(make_config("b", 1));

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);

    EXPECT_EQ(a.state(), SessionState::kHandshaking);
    EXPECT_EQ(b.state(), SessionState::kHandshaking);

    EXPECT_TRUE(up_both(a, b, 1100));
    EXPECT_EQ(a.state(), SessionState::kActive);
    EXPECT_EQ(b.state(), SessionState::kActive);
}

TEST(GameConnection, CloseTransitionsToClosed) {
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1));
    GameConnection b(make_config("b", 1));
    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    a.close("test");
    EXPECT_EQ(a.state(), SessionState::kClosed);
}

// ── Send and subscribe ────────────────────────────────────────────

TEST(GameConnection, SendReliableDispatchesToSubscriber) {
    auto table = make_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1));
    GameConnection b(make_config("b", 1));
    a.set_route_table(&table);
    b.set_route_table(&table);
    b.allow_domain("internal");

    RxLog rx;
    b.subscribe(901, rx.handler());

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    const std::vector<std::uint8_t> body = {'h', 'i'};
    auto rc = a.send(901, body, Channel::kAttributes, Priority::kNormal);
    EXPECT_EQ(rc, SendCode::kAccepted);

    pump_rounds(a, b, 2000, 3);
    ASSERT_EQ(rx.got.size(), 1u);
    EXPECT_EQ(rx.got[0], "901:hi");
}

TEST(GameConnection, SendDroppableDispatches) {
    auto table = make_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1));
    GameConnection b(make_config("b", 1));
    a.set_route_table(&table);
    b.set_route_table(&table);
    b.allow_domain("internal");

    RxLog rx;
    b.subscribe(902, rx.handler());

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    const std::vector<std::uint8_t> body = {'d', 'r'};
    auto rc = a.send(902, body, Channel::kMovement, Priority::kLow);
    EXPECT_EQ(rc, SendCode::kAccepted);

    pump_rounds(a, b, 2000, 3);
    ASSERT_EQ(rx.got.size(), 1u);
    EXPECT_EQ(rx.got[0], "902:dr");
}

TEST(GameConnection, DomainGateRejectsForbidden) {
    auto table = make_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1));
    GameConnection b(make_config("b", 1));
    a.set_route_table(&table);
    b.set_route_table(&table);
    // b only allows the internal domain; 901 is internal, but a client-domain id must be rejected
    b.allow_domain("internal");

    RxLog rx;
    b.subscribe(901, rx.handler());

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    const std::vector<std::uint8_t> body = {'x'};
    // 901 is in the internal domain → accepted
    a.send(901, body, Channel::kAttributes, Priority::kNormal);
    pump_rounds(a, b, 2000, 3);
    EXPECT_EQ(rx.got.size(), 1u);

    // 5 is a client-domain id (the table defines a client domain, but b allows only internal)
    a.send(5, body, Channel::kAttributes, Priority::kNormal);
    pump_rounds(a, b, 3000, 3);
    EXPECT_EQ(rx.got.size(), 1u);  // No new entry
    EXPECT_EQ(b.stats().dispatch_rejected, 1u);  // Domain overreach is counted on the receiving side
}

TEST(GameConnection, SendPointerOverload) {
    auto table = make_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1));
    GameConnection b(make_config("b", 1));
    a.set_route_table(&table);
    b.set_route_table(&table);
    b.allow_domain("internal");

    RxLog rx;
    b.subscribe(901, rx.handler());

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    const std::uint8_t body[] = {'p', 'o', 'i', 'n', 't'};
    auto rc = a.send(901, body, sizeof(body), Channel::kAttributes, Priority::kNormal);
    EXPECT_EQ(rc, SendCode::kAccepted);

    pump_rounds(a, b, 2000, 3);
    ASSERT_EQ(rx.got.size(), 1u);
    EXPECT_EQ(rx.got[0], "901:point");
}

// ── Disconnect queueing and resend on reconnect ────────────────────────────────────

// No transport attached (kIdle): all four channels are accepted into the ring; movement stays in the ring (the link may reject and drop it),
// attributes move to the link reliable queue (disconnect queueing); they are delivered after reconnection.
TEST(GameConnection, SendQueuedAtIdleFlushesAfterUp) {
    auto table = make_table();
    GameConnection a(make_config("a", 1));
    GameConnection b(make_config("b", 1));
    a.set_route_table(&table);
    b.set_route_table(&table);
    b.allow_domain("internal");

    RxLog rx;
    b.subscribe(901, rx.handler());
    b.subscribe(902, rx.handler());

    const std::vector<std::uint8_t> body = {'x'};
    EXPECT_EQ(a.send(901, body, Channel::kAttributes, Priority::kNormal),
              SendCode::kAccepted);
    EXPECT_EQ(a.send(902, body, Channel::kMovement, Priority::kNormal),
              SendCode::kAccepted);
    a.pump(100);  // kIdle → false, but the ring/queue is retained
    // attributes have moved to the link reliable queue (disconnect queueing); movement stays in the ring
    EXPECT_EQ(a.channel_bytes(Channel::kAttributes), 0u);
    EXPECT_GT(a.channel_bytes(Channel::kMovement), 0u);
    EXPECT_EQ(a.link().reliable_pending(), 1u);

    auto [ep_a, ep_b] = make_loopback_pair();
    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    pump_rounds(a, b, 2000, 3);
    ASSERT_EQ(rx.got.size(), 2u);
    EXPECT_EQ(rx.got[0], "901:x");
    EXPECT_EQ(rx.got[1], "902:x");
}

// ── Four-channel queues (§4.1) ────────────────────────────────────

// movement sends only the latest value per id: unsent older frames are overwritten, so the newest value always arrives.
TEST(GameConnection, MovementLatestWins) {
    auto table = make_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1));
    GameConnection b(make_config("b", 1));
    a.set_route_table(&table);
    b.set_route_table(&table);
    b.allow_domain("internal");

    RxLog rx;
    b.subscribe(902, rx.handler());

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    const std::vector<std::uint8_t> v1 = {'v', '1'};
    const std::vector<std::uint8_t> v2 = {'v', '2'};
    // No pumping between the two sends: the older frame with the same id is overwritten in the ring
    EXPECT_EQ(a.send(902, v1, Channel::kMovement, Priority::kNormal),
              SendCode::kAccepted);
    EXPECT_EQ(a.send(902, v2, Channel::kMovement, Priority::kNormal),
              SendCode::kAccepted);
    EXPECT_EQ(a.session_stats().movement_overwritten, 1u);

    pump_rounds(a, b, 2000, 3);
    ASSERT_EQ(rx.got.size(), 1u);
    EXPECT_EQ(rx.got[0], "902:v2");
}

// attributes ring frees space when full: drops the oldest LOW frame, returns kTrimmedLow, and reports the count.
TEST(GameConnection, AttributesTrimLowReturnsTrimmed) {
    auto table = make_table();
    SessionConfig sc;
    sc.attributes_capacity_bytes = 120;  // 5 frames (24B each)
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1), sc);
    GameConnection b(make_config("b", 1));
    a.set_route_table(&table);
    b.set_route_table(&table);
    b.allow_domain("internal");

    RxLog rx;
    b.subscribe(901, rx.handler());

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    const std::vector<std::uint8_t> small = {'n'};
    const std::vector<std::uint8_t> big(40, 'B');  // wire 62B
    EXPECT_EQ(a.send(901, small, Channel::kAttributes, Priority::kNormal),
              SendCode::kAccepted);
    EXPECT_EQ(a.send(901, small, Channel::kAttributes, Priority::kNormal),
              SendCode::kAccepted);
    EXPECT_EQ(a.send(901, small, Channel::kAttributes, Priority::kLow),
              SendCode::kAccepted);
    EXPECT_EQ(a.send(901, small, Channel::kAttributes, Priority::kLow),
              SendCode::kAccepted);
    // 96 + 62 > 120 → two LOW frames are dropped in a row to free space
    EXPECT_EQ(a.send(901, big, Channel::kAttributes, Priority::kLow),
              SendCode::kTrimmedLow);
    EXPECT_EQ(a.session_stats().trimmed_low_dropped, 2u);

    pump_rounds(a, b, 2000, 3);
    ASSERT_EQ(rx.got.size(), 3u);
    EXPECT_EQ(rx.got[0], "901:n");    // Both NORM frames are preserved
    EXPECT_EQ(rx.got[1], "901:n");
    EXPECT_EQ(rx.got[2], "901:" + std::string(40, 'B'));
}

// attributes watermark tiers (§4.2): from hard onward NORM is rejected and HIGH passes; cut freezes everything.
TEST(GameConnection, AttributesHardRejectsNormalAdmitsHigh) {
    auto table = make_table();
    SessionConfig sc;
    sc.attributes_capacity_bytes = 96;  // 4 frames (24B each)
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1), sc);
    GameConnection b(make_config("b", 1));
    a.set_route_table(&table);
    b.set_route_table(&table);
    b.allow_domain("internal");

    RxLog rx;
    b.subscribe(901, rx.handler());

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    const std::vector<std::uint8_t> body = {'x', 'x'};
    SendCode rc = SendCode::kAccepted;
    for (int i = 0; i < 3; ++i) {  // 0/24/48 occupied → ok/ok/soft, all accepted
        rc = a.send(901, body, Channel::kAttributes, Priority::kNormal);
        EXPECT_EQ(rc, SendCode::kAccepted);
    }
    EXPECT_EQ(a.send(901, body, Channel::kAttributes, Priority::kNormal),
              SendCode::kBackPressured);  // 72/96 = hard → NORM rejected
    EXPECT_EQ(a.send(901, body, Channel::kAttributes, Priority::kHigh),
              SendCode::kAccepted);       // hard lets HIGH through → 96 (cut)
    EXPECT_EQ(a.send(901, body, Channel::kAttributes, Priority::kNormal),
              SendCode::kBackPressured);  // cut freezes everything
    EXPECT_EQ(a.channel_bytes(Channel::kAttributes), 96u);
}

// events (reliable, never dropped): reject when the ring is full; cut freezes it — not eligible for trimming.
TEST(GameConnection, EventsRejectOnOverflow) {
    auto table = make_table();
    SessionConfig sc;
    sc.events_capacity_bytes = 40;  // 1 frame
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1), sc);
    GameConnection b(make_config("b", 1));
    a.set_route_table(&table);
    b.set_route_table(&table);
    b.allow_domain("internal");

    RxLog rx;
    b.subscribe(902, rx.handler());

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    const std::vector<std::uint8_t> body = {'e'};
    EXPECT_EQ(a.send(902, body, Channel::kEvents, Priority::kHigh),
              SendCode::kAccepted);
    EXPECT_EQ(a.send(902, body, Channel::kEvents, Priority::kHigh),
              SendCode::kBackPressured);  // Reject when full (no trimming)
    pump_rounds(a, b, 2000, 3);
    ASSERT_EQ(rx.got.size(), 1u);
    // Acceptance resumes after draining
    EXPECT_EQ(a.send(902, body, Channel::kEvents, Priority::kHigh),
              SendCode::kAccepted);
}

// control has its own small budget: pass within budget, reject when full; still usable when attributes is cut.
TEST(GameConnection, ControlOwnBudgetAndNeverFrozen) {
    auto table = make_table();
    SessionConfig sc;
    sc.attributes_capacity_bytes = 96;  // 4 frames
    sc.control_capacity_bytes = 40;     // 1 frame
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1), sc);
    GameConnection b(make_config("b", 1));
    a.set_route_table(&table);
    b.set_route_table(&table);
    b.allow_domain("internal");

    RxLog rx;
    b.subscribe(901, rx.handler());
    b.subscribe(902, rx.handler());

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    const std::vector<std::uint8_t> body = {'c'};
    // Fill attributes up to cut
    for (int i = 0; i < 4; ++i) {
        const std::vector<std::uint8_t> pad(2, 'x');
        EXPECT_EQ(a.send(901, pad, Channel::kAttributes, Priority::kHigh),
                  SendCode::kAccepted);
    }
    EXPECT_EQ(a.send(901, body, Channel::kAttributes, Priority::kNormal),
              SendCode::kBackPressured);  // attributes cut
    // control has an independent budget: unaffected by an attributes cut
    EXPECT_EQ(a.send(902, body, Channel::kControl, Priority::kHigh),
              SendCode::kAccepted);
    EXPECT_EQ(a.send(902, body, Channel::kControl, Priority::kHigh),
              SendCode::kBackPressured);  // Its own budget is full
    pump_rounds(a, b, 2000, 3);
    ASSERT_EQ(rx.got.size(), 5u);  // 4×attributes pad + 1×control
}

// ── Scene-thread dispatch (§3 threading model) ───────────────────────────

TEST(GameConnection, SceneThreadDeliveryDefersHandler) {
    auto table = make_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1));
    GameConnection b(make_config("b", 1));
    a.set_route_table(&table);
    b.set_route_table(&table);
    b.allow_domain("internal");

    RxLog rx;
    b.subscribe(901, rx.handler());

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    const std::vector<std::uint8_t> body = {'d', 'e', 'f'};
    EXPECT_EQ(a.send(901, body, Channel::kAttributes, Priority::kNormal),
              SendCode::kAccepted);
    // Pump without drain: frames reached the receiver but handlers have not run (scene-thread dispatch)
    for (int i = 0; i < 3; ++i) {
        a.pump(2000 + i);
        b.pump(2000 + i);
    }
    EXPECT_TRUE(rx.got.empty());

    b.drain_inbound();
    ASSERT_EQ(rx.got.size(), 1u);
    EXPECT_EQ(rx.got[0], "901:def");
}

// Dispatch queue depth: drop the oldest on overflow (§4.3 upstream throttling belongs to the IO thread; this is a backstop gate).
TEST(GameConnection, InboundQueueDropsOldest) {
    auto table = make_table();
    SessionConfig sc;
    sc.inbound_queue_depth = 2;
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1));
    GameConnection b(make_config("b", 1), sc);
    a.set_route_table(&table);
    b.set_route_table(&table);
    b.allow_domain("internal");

    RxLog rx;
    b.subscribe(901, rx.handler());

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    for (std::uint8_t c = '1'; c <= '3'; ++c) {
        const std::vector<std::uint8_t> body = {c};
        a.send(901, body, Channel::kAttributes, Priority::kNormal);
    }
    pump_rounds(a, b, 2000, 3);  // b pumps in 3 frames in one go → queue depth 2 drops the oldest
    ASSERT_EQ(rx.got.size(), 2u);
    EXPECT_EQ(rx.got[0], "901:2");
    EXPECT_EQ(rx.got[1], "901:3");
    EXPECT_EQ(b.session_stats().inbound_dropped, 1u);
}

// ── Resuming (§2/§3) ─────────────────────────────────────

// Reconnect within the same epoch: kResuming window → on_resume reports the missing_seq range → kActive;
// The link resends unacknowledged frames exactly once.
TEST(GameConnection, ResumeCallbackWithMissingRange) {
    auto table = make_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1));
    GameConnection b(make_config("b", 1));
    a.set_route_table(&table);
    b.set_route_table(&table);
    b.allow_domain("internal");

    bool resume_fired = false;
    ResumeInfo got;
    SessionState seen_in_callback = SessionState::kClosed;
    a.set_session_sink(SessionSink{
        nullptr,
        [&](const ResumeInfo& r) {
            resume_fired = true;
            got = r;
            seen_in_callback = a.state();
        },
        nullptr,
    });

    RxLog rx;
    b.subscribe(901, rx.handler());

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    // Send a reliable frame and pump only a (b is not pumped → no ack → nonempty missing range)
    const std::vector<std::uint8_t> body = {'m'};
    EXPECT_EQ(a.send(901, body, Channel::kAttributes, Priority::kNormal),
              SendCode::kAccepted);
    a.pump(1300);
    a.pump(1301);
    EXPECT_EQ(a.link().last_sent_seq(), 1u);
    EXPECT_EQ(a.link().acked_seq(), 0u);

    // Peer disconnects → a detects it and records a resume candidate
    b.close("restart");
    pump_rounds(a, b, 2000, 3);
    EXPECT_EQ(a.state(), SessionState::kClosed);

    // Reconnect within the same epoch → recovery
    auto [ep2_a, ep2_b] = make_loopback_pair();
    a.attach(std::move(ep2_a), 3000);
    b.attach(std::move(ep2_b), 3000);
    EXPECT_TRUE(up_both(a, b, 3100));
    EXPECT_TRUE(resume_fired);
    EXPECT_TRUE(got.resumed);
    EXPECT_EQ(got.first_missing_seq, 1u);
    EXPECT_EQ(got.last_missing_seq, 1u);
    EXPECT_EQ(seen_in_callback, SessionState::kResuming);
    EXPECT_EQ(a.session_stats().resumes, 1u);
    EXPECT_EQ(a.state(), SessionState::kActive);

    // Link resend: the unacknowledged frame arrives exactly once
    pump_rounds(a, b, 4000, 3);
    ASSERT_EQ(rx.got.size(), 1u);
    EXPECT_EQ(rx.got[0], "901:m");
}

// Resume window expired: same epoch but past TTL → fresh session, no callback.
TEST(GameConnection, ResumeTtlExpiryFreshSession) {
    auto table = make_table();
    SessionConfig sc;
    sc.resume_ttl_ms = 500;
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1), sc);
    GameConnection b(make_config("b", 1));
    a.set_route_table(&table);
    b.set_route_table(&table);
    b.allow_domain("internal");

    bool resume_fired = false;
    a.set_session_sink(SessionSink{
        nullptr,
        [&](const ResumeInfo&) { resume_fired = true; },
        nullptr,
    });

    RxLog rx;
    b.subscribe(901, rx.handler());

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    const std::vector<std::uint8_t> body = {'m'};
    EXPECT_EQ(a.send(901, body, Channel::kAttributes, Priority::kNormal),
              SendCode::kAccepted);
    a.pump(1300);
    b.close("restart");
    pump_rounds(a, b, 2000, 3);

    // Reconnection occurs 1000ms after disconnect > TTL 500ms → fresh session
    auto [ep2_a, ep2_b] = make_loopback_pair();
    a.attach(std::move(ep2_a), 3000);
    b.attach(std::move(ep2_b), 3000);
    EXPECT_TRUE(up_both(a, b, 3100));
    EXPECT_FALSE(resume_fired);
    EXPECT_EQ(a.session_stats().resumes, 0u);
    EXPECT_EQ(a.state(), SessionState::kActive);
}

// Peer restarted (epoch changed): no recovery — the missing range and old-generation seq are invalidated together.
TEST(GameConnection, PeerRestartNotResume) {
    auto table = make_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1));
    GameConnection b(make_config("b", 1));
    a.set_route_table(&table);
    b.set_route_table(&table);
    b.allow_domain("internal");

    bool resume_fired = false;
    a.set_session_sink(SessionSink{
        nullptr,
        [&](const ResumeInfo&) { resume_fired = true; },
        nullptr,
    });

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    const std::vector<std::uint8_t> body = {'m'};
    EXPECT_EQ(a.send(901, body, Channel::kAttributes, Priority::kNormal),
              SendCode::kAccepted);
    a.pump(1300);
    b.close("restart");
    pump_rounds(a, b, 2000, 3);

    // New-generation peer (epoch 2) → no recovery; old-generation unacknowledged frames are cleared with the reliable queue
    auto [ep2_a, ep2_b] = make_loopback_pair();
    GameConnection b2(make_config("b2", 1, /*epoch=*/2));
    b2.set_route_table(&table);
    b2.allow_domain("internal");
    a.attach(std::move(ep2_a), 3000);
    b2.attach(std::move(ep2_b), 3000);
    EXPECT_TRUE(up_both(a, b2, 3100));
    EXPECT_FALSE(resume_fired);
    EXPECT_EQ(a.session_stats().resumes, 0u);
    EXPECT_EQ(a.link().peer_epoch(), 2u);
}

// ── Backpressure watermarks (§4.2, ring criteria) ──────────────────────────────

TEST(GameConnection, WatermarkBackPressure) {
    auto table = make_table();
    SessionConfig sc;
    sc.attributes_capacity_bytes = 96;  // 4 frames (24B each)
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1), sc);
    GameConnection b(make_config("b", 1));
    a.set_route_table(&table);
    b.set_route_table(&table);
    b.allow_domain("internal");

    RxLog rx;
    b.subscribe(901, rx.handler());

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    // Keep sending without pumping: ok/soft accepted → hard rejects NORM → cut freezes everything
    const std::vector<std::uint8_t> body(2, 'x');
    SendCode rc = SendCode::kAccepted;
    for (int i = 0; i < 50; ++i) {
        rc = a.send(901, body, Channel::kAttributes, Priority::kNormal);
        if (rc != SendCode::kAccepted) {
            break;
        }
    }
    EXPECT_EQ(rc, SendCode::kBackPressured);
    EXPECT_GT(a.channel_bytes(Channel::kAttributes), 0u);
}

// ── Peer disconnect detection ──────────────────────────────────────────

TEST(GameConnection, PeerDownDetectedOnClose) {
    auto [ep_a, ep_b] = make_loopback_pair();
    GameConnection a(make_config("a", 1));
    GameConnection b(make_config("b", 1));

    std::vector<LinkDownReason> a_down_reasons;
    a.set_session_sink(SessionSink{
        nullptr,
        nullptr,
        [&](LinkDownReason r) { a_down_reasons.push_back(r); },
    });

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    EXPECT_TRUE(up_both(a, b, 1100));

    // b disconnects proactively → a detects it via EOF
    b.close("peer restart");
    pump_rounds(a, b, 2000, 3);
    EXPECT_EQ(a.state(), SessionState::kClosed);
    EXPECT_EQ(a_down_reasons.size(), 1u);
}
