// net M1 core tests (LinkTests).
//
// Increment 1 coverage (frame delimiting):
//   1. CRC32C known vectors ("123456789" → 0xE3069283) and the empty-string
//      vector;
//   2. encode→parse round-trip (empty payload / payload / control flag /
//      several frames back to back);
//   3. streaming feed: byte-by-byte and arbitrary splits must equal a single
//      whole-buffer feed;
//   4. bad-header resync: magic corrupt / header checksum corrupt → byte-wise
//      scan-and-drop until the next good frame, with resync_dropped accounting;
//   5. payload tail-checksum corrupt → fatal (the link must disconnect);
//   6. len above the cap → fatal;
//   7. header checksum guards len: tampering the len byte is always caught by
//      hcrc (resync, not a misread).

#include "apollo/net/link/dispatcher.hpp"
#include "apollo/net/link/frame.hpp"
#include "apollo/net/link/interserver_link.hpp"
#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/link/route_table.hpp"
#include "apollo/net/link/tcp_transport.hpp"
#include "apollo/net/link/watermark.hpp"

#include <chrono>
#include <cstring>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <exception>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#define TEST_ASSERT(cond, msg)                                                           \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL: " << (msg) << " (" << __FILE__ << ":" << __LINE__ << ")" \
                      << std::endl;                                                      \
            return false;                                                                \
        }                                                                                \
    } while (0)

namespace {

using namespace apollo::net::link;

bool test_crc32c_vectors() {
    // Castagnoli standard check vectors.
    const std::string check = "123456789";
    TEST_ASSERT(crc32c(reinterpret_cast<const std::uint8_t*>(check.data()), check.size()) ==
                    0xE3069283u,
                "crc32c check vector");
    TEST_ASSERT(crc32c(nullptr, 0) == 0x00000000u, "crc32c empty vector");
    const std::string check32 = "The quick brown fox jumps over the lazy dog";
    TEST_ASSERT(crc32c(reinterpret_cast<const std::uint8_t*>(check32.data()), check32.size()) ==
                    0x22620404u,
                "crc32c fox vector");
    return true;
}

bool test_roundtrip() {
    std::vector<std::uint8_t> wire;
    const std::vector<std::uint8_t> p1 = {'h', 'e', 'l', 'l', 'o'};
    const std::vector<std::uint8_t> p2;  // empty payload
    std::vector<std::uint8_t> p3(300);
    for (std::size_t i = 0; i < p3.size(); ++i) {
        p3[i] = static_cast<std::uint8_t>(i * 7);
    }
    append_frame(wire, 1, 0, p1);
    append_frame(wire, 2, kFlagControl, p2);
    append_frame(wire, 3, 0, p3);

    FrameParser parser;
    ParseOutcome out = parser.feed(wire);
    TEST_ASSERT(!out.fatal, "roundtrip not fatal");
    TEST_ASSERT(out.frames.size() == 3, "three frames parsed");
    TEST_ASSERT(out.resync_dropped == 0, "no resync on clean stream");
    TEST_ASSERT(out.frames[0].seq == 1 && out.frames[0].payload == p1 && !is_control(out.frames[0]),
                "frame 1 payload");
    TEST_ASSERT(out.frames[1].seq == 2 && out.frames[1].payload.empty() && is_control(out.frames[1]),
                "frame 2 control empty");
    TEST_ASSERT(out.frames[2].seq == 3 && out.frames[2].payload == p3, "frame 3 large payload");
    TEST_ASSERT(parser.buffered() == 0, "no residue after full parse");
    return true;
}

bool test_stream_split_feed() {
    std::vector<std::uint8_t> wire;
    std::vector<std::uint8_t> payload(1000);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::uint8_t>(i ^ 0x5A);
    }
    append_frame(wire, 7, 0, payload);
    append_frame(wire, 8, kFlagControl, std::vector<std::uint8_t>{1, 2, 3});

    // Byte-by-byte feeding must equal a single whole-buffer feed.
    FrameParser byte_wise;
    std::vector<Frame> collected;
    for (std::uint8_t b : wire) {
        ParseOutcome o = byte_wise.feed(&b, 1);
        TEST_ASSERT(!o.fatal, "byte-wise feed not fatal");
        TEST_ASSERT(o.resync_dropped == 0, "byte-wise no resync");
        for (auto& f : o.frames) {
            collected.push_back(std::move(f));
        }
    }
    TEST_ASSERT(collected.size() == 2, "byte-wise two frames");
    TEST_ASSERT(collected[0].seq == 7 && collected[0].payload.size() == 1000, "frame A");
    TEST_ASSERT(collected[1].seq == 8 && is_control(collected[1]), "frame B");

    // Odd splits (7/13/1...) are equally equivalent.
    FrameParser odd;
    std::size_t off = 0;
    std::size_t total_frames = 0;
    const std::size_t steps[] = {7, 13, 1, 500, 64, 3, 4096};
    std::size_t step = 0;
    while (off < wire.size()) {
        const std::size_t n = std::min(steps[step % 7], wire.size() - off);
        ParseOutcome o = odd.feed(wire.data() + off, n);
        TEST_ASSERT(!o.fatal, "odd split not fatal");
        total_frames += o.frames.size();
        off += n;
        ++step;
    }
    TEST_ASSERT(total_frames == 2, "odd split two frames");
    return true;
}

bool test_resync_on_bad_magic() {
    std::vector<std::uint8_t> wire;
    const std::vector<std::uint8_t> p = {9, 8, 7};
    append_frame(wire, 5, 0, p);
    // Prepend 5 garbage bytes plus half a magic number before the header.
    const std::uint8_t garbage[] = {0x00, 0xFF, 0x50, 0x41, 0x01};
    FrameParser parser;
    ParseOutcome o1 = parser.feed(garbage, sizeof(garbage));
    TEST_ASSERT(!o1.fatal && o1.frames.empty(), "garbage only: no frames no fatal");
    ParseOutcome o2 = parser.feed(wire);
    TEST_ASSERT(!o2.fatal, "resync feed not fatal");
    TEST_ASSERT(o2.frames.size() == 1 && o2.frames[0].seq == 5, "good frame recovered");
    TEST_ASSERT(o2.resync_dropped == 5, "resync drop count");
    return true;
}

bool test_resync_on_header_crc_corrupt() {
    std::vector<std::uint8_t> wire;
    append_frame(wire, 11, 0, std::vector<std::uint8_t>{'x'});
    // Corrupt the len byte inside the header (offset 8) — hcrc must catch it
    // and take the resync path, not a misread.
    wire[8] ^= 0xFF;
    std::vector<std::uint8_t> wire2;
    append_frame(wire2, 12, 0, std::vector<std::uint8_t>{'y'});
    wire.insert(wire.end(), wire2.begin(), wire2.end());

    FrameParser parser;
    ParseOutcome out = parser.feed(wire);
    TEST_ASSERT(!out.fatal, "header corruption resyncs, not fatal");
    TEST_ASSERT(out.frames.size() == 1 && out.frames[0].seq == 12, "second frame recovered");
    // Frame 1's full length (16B header + 1B payload + 4B tail checksum) is
    // dropped by the byte-wise scan.
    TEST_ASSERT(out.resync_dropped == kFrameHeaderSize + 1 + kFrameTailSize,
                "first frame dropped byte-wise");
    return true;
}

bool test_payload_crc_fatal() {
    std::vector<std::uint8_t> wire;
    append_frame(wire, 21, 0, std::vector<std::uint8_t>{1, 2, 3, 4, 5, 6, 7, 8});
    wire[kFrameHeaderSize] ^= 0x01;  // corrupt the first payload byte (tail checksum must fail)

    FrameParser parser;
    ParseOutcome out = parser.feed(wire);
    TEST_ASSERT(out.fatal, "payload corruption is fatal");
    TEST_ASSERT(out.frames.empty(), "no frames on fatal");
    return true;
}

bool test_oversize_len_fatal() {
    std::vector<std::uint8_t> wire;
    append_frame(wire, 31, 0, std::vector<std::uint8_t>{1});
    wire[8] = 0xFF;  // len low byte
    wire[9] = 0xFF;
    wire[10] = 0x10;  // len ≈ 0x10FFFF, above the 1 MiB cap
    // Recompute hcrc so the header checksum passes (reaching the len check).
    const std::uint32_t hc = crc32c(wire.data(), 14);
    wire[14] = static_cast<std::uint8_t>(hc & 0xFF);
    wire[15] = static_cast<std::uint8_t>((hc >> 8) & 0xFF);

    FrameParser parser;
    ParseOutcome out = parser.feed(wire);
    TEST_ASSERT(out.fatal, "oversize len is fatal");
    return true;
}

// ---- Increment 2: contract route table + dispatch by id ----

using namespace apollo::net::link;

RouteEntry make_entry(std::uint16_t id, const char* domain) {
    RouteEntry e;
    e.id = id;
    e.name = "msg_" + std::to_string(id);
    e.dir = "P2P";
    e.channel = "events";
    e.domain = domain;
    e.binding = "native";
    return e;
}

bool test_route_table_basics() {
    RouteTable t;
    TEST_ASSERT(t.add(make_entry(10, "client")), "add 10");
    TEST_ASSERT(t.add(make_entry(900, "internal")), "add 900");
    TEST_ASSERT(!t.add(make_entry(10, "client")), "dup id rejected");
    TEST_ASSERT(t.size() == 2, "table size");

    const RouteEntry* e10 = t.find(10);
    TEST_ASSERT(e10 != nullptr && e10->domain == "client", "find 10");
    const RouteEntry* e900 = t.find(900);
    TEST_ASSERT(e900 != nullptr && e900->domain == "internal", "find 900");
    TEST_ASSERT(t.find(999) == nullptr, "miss returns null");
    return true;
}

bool test_route_version_from_hash() {
    const std::string h1 = "132a03c831fc18630207e5fb22272df7f97275c0abf85b32b22f75955f44a874";
    const std::string h2 = "c7b4dac8bdfa7b782f910ec2c4b5f452c1f47bcf9566d8dd4caca83d4658eaff";
    const std::uint64_t v1 = route_version_from_hash(h1);
    const std::uint64_t v2 = route_version_from_hash(h2);
    TEST_ASSERT(v1 == route_version_from_hash(h1), "deterministic");
    TEST_ASSERT(v1 != v2, "different hashes differ");
    // First 16 hex chars = 132a03c831fc1863 → big-endian u64.
    TEST_ASSERT(v1 == 0x132a03c831fc1863ull, "big-endian prefix value");
    TEST_ASSERT(route_version_from_hash("") == 0, "empty hash safe");
    TEST_ASSERT(route_version_from_hash("zzzz") == 0, "non-hex safe");
    return true;
}

bool test_compat_route_versions_from_text() {
    // Assembly text for the compat window: a comma/whitespace-separated list of
    // legacy-generation schema_hash values → the handshake version set. Same
    // contract as route_version_from_hash (first 16 hex chars, big-endian).
    const std::string h1 = "132a03c831fc18630207e5fb22272df7f97275c0abf85b32b22f75955f44a874";
    const std::string h2 = "c7b4dac8bdfa7b782f910ec2c4b5f452c1f47bcf9566d8dd4caca83d4658eaff";
    const auto two = compat_route_versions_from_text(h1 + "," + h2);
    TEST_ASSERT(two.size() == 2, "comma list parsed");
    TEST_ASSERT(two[0] == 0x132a03c831fc1863ull && two[1] == 0xc7b4dac8bdfa7b78ull,
                "big-endian prefix values");
    const auto spaced = compat_route_versions_from_text("  " + h1 + " \t\n" + h2);
    TEST_ASSERT(spaced.size() == 2, "whitespace separators");
    TEST_ASSERT(compat_route_versions_from_text("").empty(), "empty text = no window");
    TEST_ASSERT(compat_route_versions_from_text(",,,").empty(), "empty segments skipped");
    TEST_ASSERT(compat_route_versions_from_text("zzzz").empty(),
                "zero-value tokens skipped");
    return true;
}

bool test_dispatcher_gates() {
    RouteTable t;
    t.add(make_entry(900, "internal"));
    t.add(make_entry(901, "internal"));
    t.add(make_entry(10, "client"));

    Dispatcher d;
    d.set_route_table(&t);

    std::uint16_t got_id = 0;
    std::size_t got_size = 100;
    int hits = 0;
    d.set_handler(900, [&](std::uint16_t id, const std::uint8_t* data, std::size_t size) {
        got_id = id;
        got_size = size;
        ++hits;
    });

    // No whitelist = mechanism defaults to open: hit.
    const std::uint8_t body[] = {1, 2, 3};
    TEST_ASSERT(d.dispatch(900, body, sizeof(body)) == DispatchResult::kDispatched,
                "dispatch hit without filter");
    TEST_ASSERT(hits == 1 && got_id == 900 && got_size == 3, "handler args");

    // Once the domain whitelist is closed out: internal passes the gate, client is denied.
    d.allow_domain("internal");
    TEST_ASSERT(d.dispatch(900, nullptr, 0) == DispatchResult::kDispatched, "internal passes");
    TEST_ASSERT(d.dispatch(10, nullptr, 0) == DispatchResult::kDomainForbidden,
                "client forbidden");
    TEST_ASSERT(d.dispatch(777, nullptr, 0) == DispatchResult::kUnknownId, "unknown id");
    TEST_ASSERT(d.dispatch(901, nullptr, 0) == DispatchResult::kNoHandler, "table hit no handler");

    const auto& st = d.stats();
    TEST_ASSERT(st.dispatched == 2 && st.domain_forbidden == 1 && st.unknown_id == 1 &&
                    st.no_handler == 1,
                "stats counted");
    return true;
}

bool test_dispatcher_no_table_rejects() {
    Dispatcher d;
    TEST_ASSERT(d.dispatch(1, nullptr, 0) == DispatchResult::kUnknownId,
                "no table = reject, not crash");
    return true;
}

bool test_dispatcher_handler_error() {
    // audit P1#11: an exception thrown by a handler (bad JSON / partial-frame
    // decode) must not bubble out of the transport layer — the frame is rejected
    // as a handler error (kHandlerError + handler_error count). Previously the
    // bare handler call had no catch, so a partial client frame crashed the
    // process (nlohmann parse_error / Invalid data size thrown raw).
    RouteTable t;
    t.add(make_entry(900, "internal"));

    Dispatcher d;
    d.set_route_table(&t);
    d.set_handler(900, [](std::uint16_t, const std::uint8_t*, std::size_t) {
        throw std::runtime_error("bad json");
    });

    const std::uint8_t body[] = {1, 2, 3};
    TEST_ASSERT(d.dispatch(900, body, sizeof(body)) == DispatchResult::kHandlerError,
                "handler throw → kHandlerError");
    TEST_ASSERT(d.stats().handler_error == 1 && d.stats().dispatched == 0,
                "handler error counted, not dispatched");

    // A fallback (pass-through port) throwing is rejected the same way
    Dispatcher d2;
    d2.set_route_table(&t);
    d2.set_fallback([](std::uint16_t, const std::uint8_t*, std::size_t) {
        throw std::runtime_error("bad fallback");
    });
    TEST_ASSERT(d2.dispatch(900, body, sizeof(body)) == DispatchResult::kHandlerError,
                "fallback throw → kHandlerError");
    TEST_ASSERT(d2.stats().handler_error == 1, "fallback error counted");

    // A normal handler is unaffected: kDispatched and no handler_error count
    Dispatcher d3;
    d3.set_route_table(&t);
    int hits = 0;
    d3.set_handler(900, [&](std::uint16_t, const std::uint8_t*, std::size_t) { ++hits; });
    TEST_ASSERT(d3.dispatch(900, body, sizeof(body)) == DispatchResult::kDispatched,
                "normal handler unaffected");
    TEST_ASSERT(hits == 1 && d3.stats().handler_error == 0 && d3.stats().dispatched == 1,
                "no false handler-error count");
    return true;
}

bool test_load_golden_route_json() {
#ifndef APOLLO_CONTRACT_ROUTE_JSON
    TEST_ASSERT(false, "golden path not defined");
#else
    std::ifstream in(APOLLO_CONTRACT_ROUTE_JSON);
    TEST_ASSERT(in.good(), "golden route file opens");
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    TEST_ASSERT(!text.empty(), "golden route file non-empty");

    RouteTable t;
    TEST_ASSERT(load_route_table_json(text, t), "golden parses");
    TEST_ASSERT(t.size() >= 20, "route count sane");
    TEST_ASSERT(!t.schema_hash().empty() && t.schema_hash().size() == 64, "schema hash present");
    TEST_ASSERT(!t.internal_hash().empty(), "internal hash present");

    // Contract anchor: internal-domain id 900 session_up is in the table
    // (P1-2 directory event family).
    const RouteEntry* e = t.find(900);
    TEST_ASSERT(e != nullptr && e->name == "session_up" && e->domain == "internal",
                "session_up internal anchored");
    // Client-domain anchor: id 10 move.
    const RouteEntry* m = t.find(10);
    TEST_ASSERT(m != nullptr && m->name == "move" && m->domain == "client", "move client anchored");

    // A malformed structure rejects the whole table.
    RouteTable bad;
    TEST_ASSERT(!load_route_table_json("{\"routes\": []}", bad), "empty routes rejected");
    TEST_ASSERT(!load_route_table_json("not json", bad), "garbage rejected");
    TEST_ASSERT(!load_route_table_json(
                    "{\"schema_hash\":\"a\",\"client_hash\":\"b\",\"internal_hash\":\"c\","
                    "\"routes\":[{\"id\":1},{\"id\":1}]}",
                    bad),
                "dup id in artifact rejected");
    return true;
#endif
}

// ---- Increment 3: backpressure watermarks ----

bool test_watermark_levels() {
    WatermarkConfig cfg;
    cfg.capacity_bytes = 1000;  // small capacity keeps arithmetic easy: 1‰ = 1B
    const Watermark wm(cfg);

    TEST_ASSERT(wm.level(0) == WatermarkLevel::kOk, "empty ok");
    TEST_ASSERT(wm.level(499) == WatermarkLevel::kOk, "499 ok");
    TEST_ASSERT(wm.level(500) == WatermarkLevel::kSoft, "500 soft boundary inclusive");
    TEST_ASSERT(wm.level(749) == WatermarkLevel::kSoft, "749 soft");
    TEST_ASSERT(wm.level(750) == WatermarkLevel::kHard, "750 hard boundary inclusive");
    TEST_ASSERT(wm.level(949) == WatermarkLevel::kHard, "949 hard");
    TEST_ASSERT(wm.level(950) == WatermarkLevel::kCut, "950 cut boundary inclusive");
    TEST_ASSERT(wm.level(1000) == WatermarkLevel::kCut, "full cut");
    TEST_ASSERT(wm.level(1001) == WatermarkLevel::kCut, "overfull cut");
    return true;
}

bool test_watermark_admit_matrix() {
    WatermarkConfig cfg;
    cfg.capacity_bytes = 1000;
    const Watermark wm(cfg);

    // Reliable: only cut rejects.
    TEST_ASSERT(wm.admit(WatermarkLevel::kOk, SendClass::kReliable, 10) ==
                SendCode::kAccepted, "reliable ok");
    TEST_ASSERT(wm.admit(WatermarkLevel::kHard, SendClass::kReliable, 10) ==
                SendCode::kAccepted, "reliable hard accepted");
    TEST_ASSERT(wm.admit(WatermarkLevel::kCut, SendClass::kReliable, 10) ==
                SendCode::kBackPressured, "reliable cut rejected");

    // Droppable: rejects from soft upward.
    TEST_ASSERT(wm.admit(WatermarkLevel::kOk, SendClass::kDroppable, 10) ==
                SendCode::kAccepted, "droppable ok");
    TEST_ASSERT(wm.admit(WatermarkLevel::kSoft, SendClass::kDroppable, 10) ==
                SendCode::kBackPressured, "droppable soft rejected");
    TEST_ASSERT(wm.admit(WatermarkLevel::kCut, SendClass::kDroppable, 10) ==
                SendCode::kBackPressured, "droppable cut rejected");

    // Control: the main gate always admits (the independent budget lives in
    // admit_control).
    TEST_ASSERT(wm.admit(WatermarkLevel::kCut, SendClass::kControl, 10) ==
                SendCode::kAccepted, "control bypasses main gate");

    // Control's independent budget: within budget admit, over budget reject
    // (regardless of whether the main queue is full).
    TEST_ASSERT(wm.admit_control(0, 0, 100) == SendCode::kAccepted, "control reserve ok");
    TEST_ASSERT(wm.admit_control(0, 15 * 1024 + 1, 1024) == SendCode::kBackPressured,
                "control reserve exhausted");
    TEST_ASSERT(wm.admit_control(1000, 0, 16) == SendCode::kAccepted,
                "control ok even at main cut");
    return true;
}

bool test_cut_sustainer() {
    CutSustainer s;
    TEST_ASSERT(!s.sustained_for(1000, 500), "not cutting");

    s.update(true, 1000);  // enter cut @1000ms
    TEST_ASSERT(!s.sustained_for(1499, 500), "1499ms not sustained");
    TEST_ASSERT(s.sustained_for(1500, 500), "1500ms sustained");

    s.update(false, 1600);  // leaving cut resets
    TEST_ASSERT(!s.sustained_for(5000, 500), "reset after leaving cut");

    s.update(true, 2000);
    s.update(true, 2100);  // a repeated update does not move the anchor
    TEST_ASSERT(s.sustained_for(2500, 500), "sustain anchored at first cut");
    return true;
}

// ---- Increment 4: InterServerLink (handshake / dispatch / reliable resend / backpressure / disconnect detectable) ----

using LinkClock = std::uint64_t;  // monotonic milliseconds (injected)

struct SinkRecorder {
    int ups = 0;
    int downs = 0;
    LinkDownReason last_reason = LinkDownReason::kLocalClose;
    int restarts = 0;
    std::uint64_t restart_old = 0;
    std::uint64_t restart_new = 0;

    LinkEventSink sink() {
        LinkEventSink s;
        s.on_up = [this] { ++ups; };
        s.on_down = [this](LinkDownReason r) {
            ++downs;
            last_reason = r;
        };
        s.on_peer_restart = [this](std::uint64_t o, std::uint64_t n) {
            ++restarts;
            restart_old = o;
            restart_new = n;
        };
        return s;
    }
};

struct RxLog {
    std::vector<std::string> got;

    Dispatcher::Handler handler() {
        return [this](std::uint16_t id, const std::uint8_t* data, std::size_t size) {
            got.emplace_back(std::to_string(id) + ":" +
                             std::string(reinterpret_cast<const char*>(data), size));
        };
    }
};

LinkConfig make_link_config(const char* name, std::uint64_t route_version,
                            std::uint64_t epoch = 1) {
    LinkConfig c;
    c.self_name = name;
    c.route_version = route_version;
    c.authority_epoch = epoch;
    return c;
}

RouteTable make_dispatch_table() {
    RouteTable t;
    t.add({901, "test.echo", "P2P", "control", "internal", "native"});
    t.add({5, "test.pos", "C2S", "movement", "client", "native"});
    return t;
}

// Pump four beats: one to send, one to process the receipt, one to collect the
// ack, with one spare beat as backstop.
void pump_rounds(InterServerLink& a, InterServerLink& b, LinkClock now) {
    for (int i = 0; i < 4; ++i) {
        const LinkClock t = now + static_cast<LinkClock>(i);
        a.pump(t);
        b.pump(t);
    }
}

bool up_both(InterServerLink& a, InterServerLink& b, LinkClock now) {
    pump_rounds(a, b, now);
    return a.state() == LinkState::kUp && b.state() == LinkState::kUp;
}

std::vector<std::uint8_t> tagged_payload(std::uint32_t index) {
    std::vector<std::uint8_t> p(12, 0xAB);
    for (int i = 0; i < 4; ++i) {
        p[i] = static_cast<std::uint8_t>((index >> (8 * i)) & 0xFF);
    }
    return p;
}

bool test_link_handshake_dispatch() {
    RouteTable table = make_dispatch_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    InterServerLink a(make_link_config("auth", 0x1122334455667788ull));
    InterServerLink b(make_link_config("game", 0x1122334455667788ull));
    SinkRecorder sa, sb;
    a.set_sink(sa.sink());
    b.set_sink(sb.sink());
    a.dispatcher().set_route_table(&table);
    b.dispatcher().set_route_table(&table);
    b.dispatcher().allow_domain("internal");
    RxLog rx;
    b.dispatcher().set_handler(901, rx.handler());

    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    TEST_ASSERT(up_both(a, b, 1100), "handshake completes both sides");
    TEST_ASSERT(sa.ups == 1 && sb.ups == 1, "on_up fired once each");
    TEST_ASSERT(a.peer_epoch() == 1 && b.peer_epoch() == 1, "epoch exchanged");

    const std::vector<std::uint8_t> body = {'h', 'i'};
    TEST_ASSERT(a.send(901, body, SendClass::kReliable) == SendCode::kAccepted,
                "reliable send accepted");
    pump_rounds(a, b, 2000);
    TEST_ASSERT(rx.got.size() == 1 && rx.got[0] == "901:hi", "dispatched once with body");
    TEST_ASSERT(b.stats().dispatched == 1, "dispatch mirror counted");
    TEST_ASSERT(a.stats().reliable_acked == 1 && a.reliable_pending() == 0,
                "ack round trip drained queue");

    // Domain gate (§11.3): a client-domain id that did not pass the internal
    // whitelist → rejection counted, no handler invoked, but reliable semantics
    // still return a receipt (link-layer delivery and route rejection are two
    // different things).
    TEST_ASSERT(a.send(5, body, SendClass::kReliable) == SendCode::kAccepted,
                "client-id send accepted");
    pump_rounds(a, b, 3000);
    TEST_ASSERT(rx.got.size() == 1, "forbidden domain not delivered");
    TEST_ASSERT(b.stats().dispatch_rejected == 1, "domain forbidden counted");
    TEST_ASSERT(a.stats().reliable_acked == 2, "rejected frame still acked");
    return true;
}

bool test_link_burst_no_loss_no_dup() {
    RouteTable table = make_dispatch_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    InterServerLink a(make_link_config("auth", 7));
    InterServerLink b(make_link_config("game", 7));
    a.dispatcher().set_route_table(&table);
    b.dispatcher().set_route_table(&table);
    b.dispatcher().allow_domain("internal");
    RxLog rx;
    b.dispatcher().set_handler(901, rx.handler());
    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    TEST_ASSERT(up_both(a, b, 1100), "up");

    constexpr int kCount = 200;
    for (std::uint32_t i = 0; i < kCount; ++i) {
        TEST_ASSERT(a.send(901, tagged_payload(i), SendClass::kReliable) == SendCode::kAccepted,
                    "burst send accepted");
    }
    pump_rounds(a, b, 2000);
    TEST_ASSERT(rx.got.size() == kCount, "all frames delivered");
    TEST_ASSERT(std::set<std::string>(rx.got.begin(), rx.got.end()).size() == kCount,
                "no duplicates");
    TEST_ASSERT(b.stats().dup_dropped == 0, "no dup on clean link");
    TEST_ASSERT(a.stats().reliable_acked == kCount, "all acked");
    TEST_ASSERT(a.reliable_pending() == 0 && a.queued_bytes() == 0, "queues empty");
    return true;
}

bool test_link_disconnect_detect() {
    RouteTable table = make_dispatch_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    InterServerLink a(make_link_config("auth", 7));
    InterServerLink b(make_link_config("game", 7));
    SinkRecorder sa, sb;
    a.set_sink(sa.sink());
    b.set_sink(sb.sink());
    a.dispatcher().set_route_table(&table);
    b.dispatcher().set_route_table(&table);
    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    TEST_ASSERT(up_both(a, b, 1100), "up");

    b.close();
    TEST_ASSERT(sb.downs == 1, "closer sees down immediately");
    TEST_ASSERT(sb.last_reason == LinkDownReason::kLocalClose, "closer sees local close");
    TEST_ASSERT(sa.downs == 0, "a not notified before pumping");
    TEST_ASSERT(!a.pump(1200), "a pump reports down after peer close");
    TEST_ASSERT(sa.downs == 1 && sa.last_reason == LinkDownReason::kPeerClosed,
                "peer close detected");
    TEST_ASSERT(a.state() == LinkState::kDown, "state down");

    // Send semantics while disconnected (§5.7): Droppable is rejected at once,
    // Reliable queues as usual awaiting resend.
    const std::vector<std::uint8_t> body = {'x'};
    TEST_ASSERT(a.send(901, body, SendClass::kDroppable) == SendCode::kBackPressured,
                "droppable rejected while down");
    TEST_ASSERT(a.send(901, body, SendClass::kReliable) == SendCode::kAccepted,
                "reliable queued while down");
    TEST_ASSERT(a.reliable_pending() == 1, "reliable pending for redelivery");
    return true;
}

bool test_link_redelivery_exactly_once() {
    RouteTable table = make_dispatch_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    InterServerLink a(make_link_config("auth", 7));
    InterServerLink b(make_link_config("game", 7));
    SinkRecorder sa, sb;
    a.set_sink(sa.sink());
    b.set_sink(sb.sink());
    a.dispatcher().set_route_table(&table);
    b.dispatcher().set_route_table(&table);
    b.dispatcher().allow_domain("internal");
    RxLog rx;
    b.dispatcher().set_handler(901, rx.handler());
    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    TEST_ASSERT(up_both(a, b, 1100), "up");

    // m1 has reached B but its ack dies in flight with the disconnect: A keeps
    // it unacknowledged.
    const std::vector<std::uint8_t> body = {'m', '1'};
    TEST_ASSERT(a.send(901, body, SendClass::kReliable) == SendCode::kAccepted, "m1 accepted");
    TEST_ASSERT(a.pump(2000), "flush m1");
    TEST_ASSERT(b.pump(2001), "b consumes m1");
    TEST_ASSERT(rx.got.size() == 1, "m1 dispatched");
    a.close();  // A disconnects without reading the ack — it perishes with the old transport
    TEST_ASSERT(a.reliable_pending() == 1, "m1 still unacked");

    // Reconnect with the same epoch (Link object unchanged): A resends the
    // unacknowledged frame and B judges it duplicate by its dedup watermark.
    auto [ep2_a, ep2_b] = make_loopback_pair();
    a.attach(std::move(ep2_a), 3000);
    b.attach(std::move(ep2_b), 3000);
    pump_rounds(a, b, 3100);
    TEST_ASSERT(a.state() == LinkState::kUp && b.state() == LinkState::kUp, "reconnected");
    TEST_ASSERT(sa.restarts == 0 && sb.restarts == 0, "same epoch is not a restart");
    TEST_ASSERT(rx.got.size() == 1, "redelivered frame not dispatched twice");
    TEST_ASSERT(b.stats().dup_dropped == 1, "dup detected once");
    TEST_ASSERT(a.stats().reliable_acked == 1 && a.reliable_pending() == 0,
                "m1 exactly once end to end");
    return true;
}

bool test_link_peer_restart_epoch() {
    RouteTable table = make_dispatch_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    InterServerLink a(make_link_config("auth", 7));
    auto b = std::make_unique<InterServerLink>(make_link_config("game", 7, 1));
    SinkRecorder sa;
    a.set_sink(sa.sink());
    a.dispatcher().set_route_table(&table);
    b->dispatcher().set_route_table(&table);
    b->dispatcher().allow_domain("internal");
    RxLog rx;
    b->dispatcher().set_handler(901, rx.handler());
    a.attach(std::move(ep_a), 1000);
    b->attach(std::move(ep_b), 1000);
    TEST_ASSERT(up_both(a, *b, 1100), "up");
    const std::vector<std::uint8_t> body = {'m', '1'};
    TEST_ASSERT(a.send(901, body, SendClass::kReliable) == SendCode::kAccepted, "m1 accepted");
    pump_rounds(a, *b, 2000);
    TEST_ASSERT(rx.got.size() == 1, "m1 dispatched");

    // Peer restart: process generation changes (epoch 2), Link object rebuilt.
    // Reliable frames queued at A while disconnected are cleared when the
    // restart is detected (§5.7: the old generation will never ack again; the
    // upper layer decides on resending).
    b->close();
    TEST_ASSERT(a.pump(3000) == false, "a sees peer close");
    TEST_ASSERT(a.send(901, body, SendClass::kReliable) == SendCode::kAccepted,
                "m2 queued while down");
    TEST_ASSERT(a.reliable_pending() == 1, "m2 pending");

    auto [ep2_a, ep2_b] = make_loopback_pair();
    auto b2 = std::make_unique<InterServerLink>(make_link_config("game", 7, 2));
    RxLog rx2;
    b2->dispatcher().set_route_table(&table);
    b2->dispatcher().allow_domain("internal");
    b2->dispatcher().set_handler(901, rx2.handler());
    a.attach(std::move(ep2_a), 4000);
    b2->attach(std::move(ep2_b), 4000);
    pump_rounds(a, *b2, 4100);
    TEST_ASSERT(a.state() == LinkState::kUp, "a back up");
    TEST_ASSERT(sa.restarts == 1, "peer restart event fired");
    TEST_ASSERT(sa.restart_old == 1 && sa.restart_new == 2, "epoch pair reported");
    TEST_ASSERT(a.stats().reliable_cleared == 1 && a.reliable_pending() == 0,
                "stale generation queue cleared");
    TEST_ASSERT(rx2.got.empty(), "cleared frame never reached new generation");

    // The new generation's dedup watermark is reset: a new frame is delivered
    // exactly once in order.
    TEST_ASSERT(a.send(901, body, SendClass::kReliable) == SendCode::kAccepted, "m3 accepted");
    pump_rounds(a, *b2, 5000);
    TEST_ASSERT(rx2.got.size() == 1, "m3 delivered once to new generation");
    TEST_ASSERT(b2->stats().dup_dropped == 0, "no false dup after restart");
    return true;
}

bool test_epoch_auto_mint() {
    // §5.7 process-generation auto-mint (default 0 = minted by the process): 0
    // appears only in the LinkConfig default face; constructing a Link replaces
    // it with the process constant — all links in one process share a generation
    // (zero restart events at handshake), and no cross-host uniqueness is
    // asserted from this. Explicit nonzero values are used verbatim (the restart
    // semantics unit test injects them here; see test_link_peer_restart_epoch).
    TEST_ASSERT(LinkConfig{}.authority_epoch == 0, "default config keeps mint sentinel");
    const auto minted = process_authority_epoch();
    TEST_ASSERT(minted != 0, "minted epoch is never zero");
    TEST_ASSERT(process_authority_epoch() == minted, "mint is process-stable");

    RouteTable table = make_dispatch_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    LinkConfig cfg_a;  // default epoch 0 = minted at construction (make_link_config injects 1 — don't use it)
    cfg_a.self_name = "auth";
    cfg_a.route_version = 7;
    LinkConfig cfg_b;
    cfg_b.self_name = "game";
    cfg_b.route_version = 7;
    InterServerLink a(cfg_a);
    InterServerLink b(cfg_b);  // same process: same minted value
    SinkRecorder sa;
    a.set_sink(sa.sink());
    a.dispatcher().set_route_table(&table);
    b.dispatcher().set_route_table(&table);
    b.dispatcher().allow_domain("internal");
    RxLog rx;
    b.dispatcher().set_handler(901, rx.handler());
    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    TEST_ASSERT(up_both(a, b, 1100), "default-epoch pair handshakes");
    TEST_ASSERT(sa.restarts == 0, "same process mint = no restart event");
    TEST_ASSERT(a.peer_epoch() == minted && b.peer_epoch() == minted,
                "both sides report the minted epoch");

    const std::vector<std::uint8_t> body = {'m', '1'};
    TEST_ASSERT(a.send(901, body, SendClass::kReliable) == SendCode::kAccepted, "m1 accepted");
    pump_rounds(a, b, 2000);
    TEST_ASSERT(rx.got.size() == 1, "m1 dispatched");
    return true;
}

bool test_link_send_gates() {
    LinkConfig c = make_link_config("auth", 7);
    c.watermark.capacity_bytes = 1000;  // soft 500 / hard 750 / cut 950 (per-mille defaults)
    InterServerLink a(c);
    const std::vector<std::uint8_t> body(300, 'z');

    // Disconnected (kIdle): Droppable is rejected; Reliable is queued
    // (in-flight table semantics).
    TEST_ASSERT(a.send(901, body, SendClass::kDroppable) == SendCode::kBackPressured,
                "droppable rejected while idle");
    TEST_ASSERT(a.send(901, body, SendClass::kReliable) == SendCode::kAccepted, "r1 accepted");
    TEST_ASSERT(a.send(901, body, SendClass::kReliable) == SendCode::kAccepted, "r2 accepted");
    TEST_ASSERT(a.queued_bytes() == 644, "two frames on queue");
    TEST_ASSERT(a.send(901, body, SendClass::kDroppable) == SendCode::kBackPressured,
                "droppable rejected at soft");
    TEST_ASSERT(a.send(901, body, SendClass::kReliable) == SendCode::kAccepted,
                "reliable accepted at soft");
    TEST_ASSERT(a.send(901, body, SendClass::kReliable) == SendCode::kBackPressured,
                "reliable frozen at cut");
    TEST_ASSERT(a.stats().send_rejected == 3, "rejections counted");

    // The gate resets once the link is up and drained.
    RouteTable table = make_dispatch_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    InterServerLink b(make_link_config("game", 7));
    b.dispatcher().set_route_table(&table);
    b.dispatcher().allow_domain("internal");
    a.dispatcher().set_route_table(&table);
    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    pump_rounds(a, b, 1100);
    TEST_ASSERT(a.stats().reliable_acked == 3, "queued frames delivered and acked");
    TEST_ASSERT(a.queued_bytes() == 0, "queue drained");
    TEST_ASSERT(a.send(901, body, SendClass::kReliable) == SendCode::kAccepted,
                "gate reopens after drain");
    return true;
}

bool test_link_cut_sustained_down() {
    LinkConfig c = make_link_config("auth", 7);
    c.watermark.capacity_bytes = 1000;
    c.cut_close_ms = 5000;
    c.heartbeat_timeout_ms = 60000;  // isolate heartbeat so the test exercises cut-driven disconnect
    InterServerLink a(c);
    RouteTable table = make_dispatch_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    InterServerLink b(make_link_config("game", 7));
    SinkRecorder sa;
    a.set_sink(sa.sink());
    a.dispatcher().set_route_table(&table);
    b.dispatcher().set_route_table(&table);
    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    TEST_ASSERT(up_both(a, b, 1100), "up");

    // Fill to cut and stop pumping the peer (acks never arrive): occupancy
    // sustained ≥95%.
    const std::vector<std::uint8_t> body(300, 'z');
    for (int i = 0; i < 3; ++i) {
        TEST_ASSERT(a.send(901, body, SendClass::kReliable) == SendCode::kAccepted, "fill");
    }
    TEST_ASSERT(a.pump(2000), "cut anchored");
    TEST_ASSERT(sa.downs == 0, "cut alone is not down");
    TEST_ASSERT(a.pump(4000), "sustained 2s alive");
    TEST_ASSERT(a.pump(6999), "sustained 4.999s alive");
    TEST_ASSERT(!a.pump(7000), "cut 5s -> down");
    TEST_ASSERT(sa.last_reason == LinkDownReason::kBackpressureCut, "backpressure cut reason");
    return true;
}

bool test_link_heartbeat_timeout() {
    auto [ep_a, ep_b] = make_loopback_pair();
    InterServerLink a(make_link_config("auth", 7));
    InterServerLink b(make_link_config("game", 7));
    SinkRecorder sa;
    a.set_sink(sa.sink());
    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    TEST_ASSERT(up_both(a, b, 1100), "up");
    TEST_ASSERT(a.pump(10000), "14s silent still alive");
    TEST_ASSERT(!a.pump(20000), "silent past timeout -> down");
    TEST_ASSERT(sa.last_reason == LinkDownReason::kHeartbeatTimeout, "heartbeat reason");
    return true;
}

bool test_link_route_version_mismatch() {
    auto [ep_a, ep_b] = make_loopback_pair();
    InterServerLink a(make_link_config("auth", 0xAAAA000000000000ull));
    InterServerLink b(make_link_config("game", 0xBBBB000000000000ull));
    SinkRecorder sa, sb;
    a.set_sink(sa.sink());
    b.set_sink(sb.sink());
    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    pump_rounds(a, b, 1100);
    TEST_ASSERT(a.state() == LinkState::kDown && b.state() == LinkState::kDown,
                "mismatch kills both");
    // The mismatch is detected by the side that reads the foreign Hello; the
    // other side only sees the peer close that follows.
    TEST_ASSERT(sb.last_reason == LinkDownReason::kRouteVersionMismatch, "reader detects");
    TEST_ASSERT(sa.last_reason == LinkDownReason::kPeerClosed, "other side sees close");
    return true;
}

bool test_link_compat_window() {
    // N/N-1 compat window (sdk-contract §6 release window): during a rolling
    // release each side carries an accepted set {current} ∪ {legacy}, and the
    // hello cross-check is judged against each side's own set — inside the
    // window a legacy peer handshakes normally, business keeps running, and the
    // peer generation is observable (the upper layer picks its decoding terms
    // from it).
    const std::uint64_t v_old = 0xAAAA000000000001ull;
    const std::uint64_t v_new = 0xBBBB000000000002ull;
    RouteTable table = make_dispatch_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    LinkConfig ca = make_link_config("auth", v_new);
    ca.compat_route_versions = {v_old};  // new-generation process opens a window for the legacy one
    LinkConfig cb = make_link_config("game", v_old);
    cb.compat_route_versions = {v_new};  // legacy-generation process opens a window for the new one
    InterServerLink a(ca), b(cb);
    SinkRecorder sa, sb;
    RxLog rx;
    a.set_sink(sa.sink());
    b.set_sink(sb.sink());
    a.dispatcher().set_route_table(&table);
    b.dispatcher().set_route_table(&table);
    b.dispatcher().allow_domain("internal");
    b.dispatcher().set_handler(901, rx.handler());
    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    TEST_ASSERT(up_both(a, b, 1100), "window pair up");
    TEST_ASSERT(a.peer_route_version() == v_old, "new side sees old-gen peer");
    TEST_ASSERT(b.peer_route_version() == v_new, "old side sees new-gen peer");
    // Business keeps running inside the window (reliable frame crosses the wire + ack drains the queue).
    TEST_ASSERT(a.send(901, std::vector<std::uint8_t>{'w'}, SendClass::kReliable) ==
                    SendCode::kAccepted,
                "send accepted");
    pump_rounds(a, b, 2000);
    TEST_ASSERT(rx.got.size() == 1 && rx.got[0] == "901:w", "business crosses window");
    TEST_ASSERT(a.stats().reliable_acked == 1 && a.reliable_pending() == 0,
                "ack round trip drained queue");
    return true;
}

bool test_link_compat_window_edges() {
    // Outside-window and rollback forms (sdk-contract §6 release/rollback
    // acceptance): ① N-2 against window {N, N-1} = outside-window rejection;
    // ② legacy generation after converged window close = rejection (original
    // semantics); ③ server rolled back to legacy while peer upgraded = rejection;
    // ④ both sides back on legacy = up.
    const std::uint64_t v_old = 0xAAAA000000000001ull;
    const std::uint64_t v_new = 0xBBBB000000000002ull;
    const std::uint64_t v_far = 0xCCCC000000000003ull;
    // ① Outside-window (N-2) rejection; the detecting side still reports
    // kRouteVersionMismatch.
    {
        auto [ep_a, ep_b] = make_loopback_pair();
        LinkConfig ca = make_link_config("auth", v_new);
        ca.compat_route_versions = {v_old};
        InterServerLink a(ca);
        InterServerLink b(make_link_config("game", v_far));
        SinkRecorder sa, sb;
        a.set_sink(sa.sink());
        b.set_sink(sb.sink());
        a.attach(std::move(ep_a), 1000);
        b.attach(std::move(ep_b), 1000);
        pump_rounds(a, b, 1100);
        TEST_ASSERT(a.state() == LinkState::kDown && b.state() == LinkState::kDown,
                    "outside window down");
        TEST_ASSERT(sb.last_reason == LinkDownReason::kRouteVersionMismatch,
                    "outside window flagged");
        TEST_ASSERT(sa.last_reason == LinkDownReason::kPeerClosed, "other sees close");
    }
    // ② Converged closed window (current generation with no compat) against
    // legacy: the destructive form, original semantics unchanged.
    {
        auto [ep_a, ep_b] = make_loopback_pair();
        InterServerLink a(make_link_config("auth", v_new));
        InterServerLink b(make_link_config("game", v_old));
        SinkRecorder sa, sb;
        a.set_sink(sa.sink());
        b.set_sink(sb.sink());
        a.attach(std::move(ep_a), 1000);
        b.attach(std::move(ep_b), 1000);
        pump_rounds(a, b, 1100);
        TEST_ASSERT(a.state() == LinkState::kDown && b.state() == LinkState::kDown,
                    "closed window down");
        TEST_ASSERT(sb.last_reason == LinkDownReason::kRouteVersionMismatch,
                    "closed window flagged");
    }
    // ③ Server rollback (accepted set falls back to legacy) against an upgraded peer: reject.
    {
        auto [ep_a, ep_b] = make_loopback_pair();
        LinkConfig ca = make_link_config("auth", v_old);
        ca.compat_route_versions = {v_new};
        InterServerLink a(ca);
        InterServerLink b(make_link_config("game", v_new));
        SinkRecorder sa, sb;
        a.set_sink(sa.sink());
        b.set_sink(sb.sink());
        a.attach(std::move(ep_a), 1000);
        b.attach(std::move(ep_b), 1000);
        pump_rounds(a, b, 1100);
        TEST_ASSERT(a.state() == LinkState::kDown && b.state() == LinkState::kDown,
                    "rolled-back server rejects upgraded peer");
        TEST_ASSERT(sb.last_reason == LinkDownReason::kRouteVersionMismatch,
                    "rollback flagged");
    }
    // ④ Both sides back on legacy (rollback converged): up.
    {
        auto [ep_a, ep_b] = make_loopback_pair();
        InterServerLink a(make_link_config("auth", v_old));
        InterServerLink b(make_link_config("game", v_old));
        SinkRecorder sa, sb;
        a.set_sink(sa.sink());
        b.set_sink(sb.sink());
        a.attach(std::move(ep_a), 1000);
        b.attach(std::move(ep_b), 1000);
        TEST_ASSERT(up_both(a, b, 1100), "rollback converged up");
    }
    return true;
}

bool test_link_droppable_cleared_on_down() {
    RouteTable table = make_dispatch_table();
    auto [ep_a, ep_b] = make_loopback_pair();
    InterServerLink a(make_link_config("auth", 7));
    InterServerLink b(make_link_config("game", 7));
    SinkRecorder sa;
    a.set_sink(sa.sink());
    a.dispatcher().set_route_table(&table);
    b.dispatcher().set_route_table(&table);
    a.attach(std::move(ep_a), 1000);
    b.attach(std::move(ep_b), 1000);
    TEST_ASSERT(up_both(a, b, 1100), "up");

    // Queued, unflushed droppables are discarded on disconnect (§5.7 OneWay
    // defaults to dropping), with a visible count.
    const std::vector<std::uint8_t> body = {'d'};
    for (int i = 0; i < 3; ++i) {
        TEST_ASSERT(a.send(901, body, SendClass::kDroppable) == SendCode::kAccepted,
                    "droppable queued");
    }
    a.close();
    TEST_ASSERT(sa.last_reason == LinkDownReason::kLocalClose, "local close");
    TEST_ASSERT(a.stats().droppable_dropped == 3, "queued droppable discarded on down");
    TEST_ASSERT(a.queued_bytes() == 0, "droppable queue cleared");
    return true;
}

// ---- Increment 5: TCP base (TcpTransport / TcpConnector / TcpListener) ----

#if !defined(_WIN32)

bool test_tcp_raw_echo() {
    TcpListener listener;
    TEST_ASSERT(listener.start("127.0.0.1", 0), "listener binds ephemeral port");
    TEST_ASSERT(listener.port() != 0, "bound port observed");

    TcpConnector connector;
    TEST_ASSERT(connector.start("127.0.0.1", listener.port(), 3000, 1000), "connect started");
    TcpConnector::PumpResult r = TcpConnector::PumpResult::kInProgress;
    for (int i = 0; i < 100 && r == TcpConnector::PumpResult::kInProgress; ++i) {
        r = connector.pump(1000 + static_cast<std::uint64_t>(i) * 10);
    }
    TEST_ASSERT(r == TcpConnector::PumpResult::kConnected, "loopback connects");
    auto client = connector.take_transport();
    TEST_ASSERT(client != nullptr, "transport handed out");
    TEST_ASSERT(connector.state() == ConnectState::kIdle, "connector released fd");

    auto server = listener.accept();
    TEST_ASSERT(server != nullptr, "accept yields transport");

    const std::vector<std::uint8_t> payload = {'p', 'i', 'n', 'g'};
    TEST_ASSERT(client->write(payload.data(), payload.size()) ==
                static_cast<int>(payload.size()), "client write");
    std::uint8_t buf[16] = {};
    int n = 0;
    for (int i = 0; i < 100 && n == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        n = server->read(buf, sizeof buf);
    }
    TEST_ASSERT(n == 4 && std::memcmp(buf, "ping", 4) == 0, "server reads payload");

    TEST_ASSERT(server->write(payload.data(), payload.size()) == 4, "server write");
    n = 0;
    for (int i = 0; i < 100 && n == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        n = client->read(buf, sizeof buf);
    }
    TEST_ASSERT(n == 4 && std::memcmp(buf, "ping", 4) == 0, "client reads echo");

    // EOF semantics: after the peer closes, the reader sees -1.
    server->close();
    n = 0;
    for (int i = 0; i < 100 && n == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        n = client->read(buf, sizeof buf);
    }
    TEST_ASSERT(n == -1, "peer close surfaces as EOF");
    return true;
}

bool test_tcp_connector_refused() {
    // Bind a port then drop it: a port with no local listener (within the
    // port-reuse window).
    std::uint16_t dead_port = 0;
    {
        TcpListener probe;
        TEST_ASSERT(probe.start("127.0.0.1", 0), "probe binds");
        dead_port = probe.port();
    }
    TcpConnector connector;
    TEST_ASSERT(connector.start("127.0.0.1", dead_port, 3000, 1000), "connect started");
    TcpConnector::PumpResult r = TcpConnector::PumpResult::kInProgress;
    for (int i = 0; i < 100 && r == TcpConnector::PumpResult::kInProgress; ++i) {
        r = connector.pump(1000 + static_cast<std::uint64_t>(i) * 10);
    }
    TEST_ASSERT(r == TcpConnector::PumpResult::kFailed, "refused connection fails");
    TEST_ASSERT(connector.failure() == ConnectFailure::kNoSuchPort, "refused -> no such port");
    TEST_ASSERT(connector.take_transport() == nullptr, "no transport on failure");
    return true;
}

bool test_tcp_connector_timeout() {
    // RFC1918 non-routable address: SYN gets no reply, triggering a one-shot
    // timeout (in a sandbox with immediate unreachability it degrades to an
    // immediate kNoSuchPort — still closed out as a typed failure; both states
    // count as passing).
    TcpConnector connector;
    TEST_ASSERT(connector.start("10.255.255.1", 81, 100, 1000), "connect started");
    TcpConnector::PumpResult r = TcpConnector::PumpResult::kInProgress;
    for (int i = 0; i < 100 && r == TcpConnector::PumpResult::kInProgress; ++i) {
        r = connector.pump(1000 + static_cast<std::uint64_t>(i) * 10);
    }
    TEST_ASSERT(r == TcpConnector::PumpResult::kFailed, "unreachable target fails");
    TEST_ASSERT(connector.failure() == ConnectFailure::kTimedOut ||
                    connector.failure() == ConnectFailure::kNoSuchPort,
                "typed failure reason");
    return true;
}

bool test_tcp_connector_bad_host() {
    TcpConnector connector;
    // The bad-hostname negative case does not depend on resolver behavior:
    // sandboxes fake-ip-resolve any bogus name, and Darwin resolves an empty
    // hostname to the local machine. So only verify that "no usable target
    // resolves → typed failure, no crash and no hang": glibc surfaces it
    // synchronously in start (EAI_NONAME), Darwin surfaces it asynchronously in
    // connect (resolves to localhost → connection refused).
    if (connector.start("", 80, 1000, 1000)) {
        TcpConnector::PumpResult r = TcpConnector::PumpResult::kInProgress;
        for (int i = 0; i < 300 && r == TcpConnector::PumpResult::kInProgress; ++i) {
            r = connector.pump(1000 + static_cast<std::uint64_t>(i) * 10);
        }
        TEST_ASSERT(r == TcpConnector::PumpResult::kFailed, "bad host fails async");
        TEST_ASSERT(connector.failure() == ConnectFailure::kSystemError ||
                        connector.failure() == ConnectFailure::kNoSuchPort ||
                        connector.failure() == ConnectFailure::kTimedOut,
                    "typed failure");
    } else {
        TEST_ASSERT(connector.state() == ConnectState::kFailed, "state failed");
        TEST_ASSERT(connector.failure() == ConnectFailure::kSystemError,
                    "dns -> system error");
        TEST_ASSERT(connector.pump(2000) == TcpConnector::PumpResult::kFailed,
                    "stays failed");
    }
    return true;
}

bool test_tcp_link_pair_e2e() {
    // Full chain: listener + connector produce a TCP transport →
    // InterServerLink handshake → reliable business frame delivered exactly
    // once (real sockets, not the loopback seam).
    RouteTable table = make_dispatch_table();
    TcpListener listener;
    TEST_ASSERT(listener.start("127.0.0.1", 0), "listener up");

    InterServerLink b(make_link_config("game", 7));
    b.dispatcher().set_route_table(&table);
    b.dispatcher().allow_domain("internal");
    RxLog rx;
    b.dispatcher().set_handler(901, rx.handler());

    InterServerLink a(make_link_config("auth", 7));
    a.dispatcher().set_route_table(&table);

    TcpConnector connector;
    TEST_ASSERT(connector.start("127.0.0.1", listener.port(), 3000, 1000), "connect started");
    // Alternate pumps: connector, listener and both links share one host pump
    // tick. Sleep ≥2ms per tick — a bare spin always flakes on macOS CI (kernel
    // delivery needs real time; retry-loop discipline).
    for (int i = 0; i < 200 && a.state() == LinkState::kIdle; ++i) {
        const std::uint64_t t = 1000 + static_cast<std::uint64_t>(i) * 5;
        connector.pump(t);
        if (auto t_a = connector.take_transport()) {
            a.attach(std::move(t_a), t);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    for (int i = 0; i < 200 && b.state() == LinkState::kIdle; ++i) {
        const std::uint64_t t = 1500 + static_cast<std::uint64_t>(i) * 5;
        if (auto t_b = listener.accept()) {
            b.attach(std::move(t_b), t);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    for (int i = 0; i < 200 && (a.state() != LinkState::kUp || b.state() != LinkState::kUp); ++i) {
        const std::uint64_t t = 2000 + static_cast<std::uint64_t>(i) * 5;
        a.pump(t);
        b.pump(t);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    TEST_ASSERT(a.state() == LinkState::kUp && b.state() == LinkState::kUp, "up over TCP");

    // Forward one frame: exactly once to B.
    TEST_ASSERT(a.send(901, std::vector<std::uint8_t>{'t', 'c', 'p'}, SendClass::kReliable) ==
                SendCode::kAccepted, "forward send accepted");
    for (int i = 0; i < 200 && rx.got.empty(); ++i) {
        const std::uint64_t t = 2500 + static_cast<std::uint64_t>(i) * 5;
        a.pump(t);
        b.pump(t);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    TEST_ASSERT(rx.got.size() == 1 && rx.got[0] == "901:tcp", "reliable frame delivered");

    // Reverse one frame + bidirectional acks draining to close out.
    TEST_ASSERT(b.send(901, std::vector<std::uint8_t>{'o', 'k'}, SendClass::kReliable) ==
                SendCode::kAccepted, "reverse send accepted");
    for (int i = 0; i < 50; ++i) {
        const std::uint64_t t = 3000 + static_cast<std::uint64_t>(i) * 5;
        a.pump(t);
        b.pump(t);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (b.stats().reliable_acked == 1) {
            break;
        }
    }
    TEST_ASSERT(b.stats().reliable_acked == 1, "reverse ack round trip");
    TEST_ASSERT(a.stats().reliable_acked == 1, "forward ack round trip");
    return true;
}

// ---- Increment 5: Link manager (named endpoints / exponential backoff / fleet event coupling) ----

bool test_manager_backoff_schedule() {
    std::uint16_t dead_port = 0;
    {
        TcpListener probe;
        TEST_ASSERT(probe.start("127.0.0.1", 0), "probe binds");
        dead_port = probe.port();
    }
    LinkManagerConfig mc;
    mc.self_name = "auth";
    mc.backoff_initial_ms = 100;
    mc.backoff_max_ms = 400;
    LinkManager mgr(mc);
    EndpointConfig ep;
    ep.name = "game";
    ep.host = "127.0.0.1";
    ep.port = dead_port;
    TEST_ASSERT(mgr.add_endpoint(ep), "endpoint added");

    // Failed-dial backoff sequence: intervals are initial×2^n capped
    // (100/200/400/400…). Observation point = the dial instant (10ms stepping
    // pump; error ≤ step size + refusal-settling latency).
    std::uint64_t t = 1000;
    mgr.pump(t);  // attempt 1
    TEST_ASSERT(mgr.dial_attempts("game") == 1, "first dial");
    std::vector<std::uint64_t> at{t};
    while (at.size() < 4 && t < 20000) {
        mgr.pump(t += 10);
        if (mgr.dial_attempts("game") == at.size() + 1) {
            at.push_back(t);
        }
    }
    TEST_ASSERT(at.size() == 4, "four attempts recorded");
    TEST_ASSERT(at[1] - at[0] >= 100, "gap1 >= initial backoff");
    TEST_ASSERT(at[2] - at[1] >= 200, "gap2 >= doubled");
    TEST_ASSERT(at[3] - at[2] >= 400, "gap3 >= capped");
    TEST_ASSERT(at[3] - at[2] <= 500, "cap holds (no unbounded growth)");
    return true;
}

bool test_manager_fleet_gate() {
    std::uint16_t dead_port = 0;
    {
        TcpListener probe;
        TEST_ASSERT(probe.start("127.0.0.1", 0), "probe binds");
        dead_port = probe.port();
    }
    LinkManagerConfig mc;
    mc.self_name = "auth";
    mc.backoff_initial_ms = 1000;  // backoff window exceeds the whole observation span — the gate is the only dial-governing factor
    mc.backoff_max_ms = 2000;
    LinkManager mgr(mc);
    EndpointConfig ep;
    ep.name = "game";
    ep.host = "127.0.0.1";
    ep.port = dead_port;
    mgr.add_endpoint(ep);

    std::uint64_t t = 1000;
    mgr.pump(t);
    for (int i = 0; i < 30; ++i) {
        mgr.pump(t += 10);  // attempt 1 settles as failed (loopback refuses instantly)
    }
    TEST_ASSERT(mgr.dial_attempts("game") == 1, "attempted once");

    // Fleet-down notice: no dialing during a span that crosses the original
    // backoff moment (do not dial a dead process).
    mgr.notify_fleet_down("game", t);
    for (int i = 0; i < 40; ++i) {
        mgr.pump(t += 100);
    }
    TEST_ASSERT(mgr.dial_attempts("game") == 1, "no dial while fleet down");

    // Fleet-up notice: backoff reset + immediate redial.
    mgr.notify_fleet_up("game", t);
    mgr.pump(t + 1);
    TEST_ASSERT(mgr.dial_attempts("game") == 2, "immediate dial on fleet up");
    return true;
}

bool test_manager_pair_e2e() {
    // Two managers dialing each other: passive("game") listens while
    // active("auth") dials — full-chain real-TCP handshake + bidirectional
    // reliable, with the full event surface.
    RouteTable table = make_dispatch_table();
    LinkManagerConfig mca;
    mca.self_name = "auth";
    mca.route_version = 7;
    mca.backoff_initial_ms = 50;
    mca.backoff_max_ms = 200;
    LinkManagerConfig mcb = mca;
    mcb.self_name = "game";
    LinkManager mgr_a(mca), mgr_b(mcb);

    int a_ups = 0, b_ups = 0;
    mgr_a.on_up([&](const std::string&) { ++a_ups; });
    mgr_b.on_up([&](const std::string&) { ++b_ups; });

    EndpointConfig pa;
    pa.name = "auth";  // the passive side registers the peer name (for the listening socket)
    pa.host = "127.0.0.1";
    pa.role = EndpointRole::kPassive;
    TEST_ASSERT(mgr_b.add_endpoint(pa), "passive endpoint bound");

    EndpointConfig aa;
    aa.name = "game";
    aa.host = "127.0.0.1";
    aa.port = mgr_b.endpoint_port("auth");
    TEST_ASSERT(aa.port != 0, "ephemeral port observed");
    TEST_ASSERT(mgr_a.add_endpoint(aa), "active endpoint added");

    InterServerLink* la = mgr_a.link("game");
    InterServerLink* lb = nullptr;  // passive fan-out: attached by the listener when it comes up
    TEST_ASSERT(la != nullptr, "active link exposed");
    RxLog rx, rx_a;
    mgr_b.set_peer_listener([&](InterServerLink& peer) {
        peer.dispatcher().set_route_table(&table);
        peer.dispatcher().allow_domain("internal");
        peer.dispatcher().set_handler(901, rx.handler());
        lb = &peer;
    });
    la->dispatcher().set_route_table(&table);
    la->dispatcher().allow_domain("internal");
    la->dispatcher().set_handler(901, rx_a.handler());

    // Pump until the handshake completes (TCP dial + accept + hello exchange;
    // a few hundred beats of budget).
    std::uint64_t t = 1000;
    for (int i = 0; i < 500; ++i) {
        t += 5;
        mgr_a.pump(t);
        mgr_b.pump(t);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (la->state() == LinkState::kUp && lb != nullptr) {
            break;
        }
    }
    TEST_ASSERT(la->state() == LinkState::kUp && lb != nullptr && lb->state() == LinkState::kUp,
                "managed pair up");
    TEST_ASSERT(lb->peer_name() == "auth", "peer self name recorded");
    TEST_ASSERT(mgr_b.peer_count("auth") == 1, "peer in register");
    TEST_ASSERT(a_ups == 1 && b_ups == 1, "manager events fired");

    // One reliable frame each direction + bidirectional acks draining.
    TEST_ASSERT(la->send(901, std::vector<std::uint8_t>{'a'}, SendClass::kReliable) ==
                    SendCode::kAccepted,
                "a send");
    TEST_ASSERT(lb->send(901, std::vector<std::uint8_t>{'b'}, SendClass::kReliable) ==
                    SendCode::kAccepted,
                "b send");
    for (int i = 0; i < 200; ++i) {
        t += 5;
        mgr_a.pump(t);
        mgr_b.pump(t);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (rx.got.size() == 1 && rx_a.got.size() == 1 &&
            la->stats().reliable_acked == 1 && lb->stats().reliable_acked == 1) {
            break;
        }
    }
    TEST_ASSERT(rx.got.size() == 1 && rx_a.got.size() == 1, "both directions delivered");
    TEST_ASSERT(rx.got[0] == "901:a" && rx_a.got[0] == "901:b", "payloads swapped true");
    TEST_ASSERT(la->stats().reliable_acked == 1 && lb->stats().reliable_acked == 1,
                "both acks round trip");
    return true;
}

bool test_manager_compat_window() {
    // Manager window forwarding: LinkManagerConfig.compat_route_versions is
    // handed down per link (active and passive fan-out share the source) —
    // during a rolling release a new-generation manager and a legacy manager
    // dial each other into a link, and the peer is registered by its
    // generation.
    RouteTable table = make_dispatch_table();
    LinkManagerConfig mca;
    mca.self_name = "auth";
    mca.route_version = 8;
    mca.compat_route_versions = {7};  // new-generation process opens a window
    LinkManagerConfig mcb = mca;
    mcb.self_name = "game";
    mcb.route_version = 7;
    mcb.compat_route_versions = {8};  // legacy-generation process opens a window
    LinkManager mgr_a(mca), mgr_b(mcb);

    EndpointConfig pb;
    pb.name = "auth";
    pb.host = "127.0.0.1";
    pb.role = EndpointRole::kPassive;
    TEST_ASSERT(mgr_b.add_endpoint(pb), "passive endpoint bound");

    EndpointConfig pa;
    pa.name = "game";
    pa.host = "127.0.0.1";
    pa.port = mgr_b.endpoint_port("auth");
    TEST_ASSERT(mgr_a.add_endpoint(pa), "active endpoint added");

    InterServerLink* la = mgr_a.link("game");
    InterServerLink* lb = nullptr;
    TEST_ASSERT(la != nullptr, "active link exposed");
    mgr_b.set_peer_listener([&](InterServerLink& peer) {
        peer.dispatcher().set_route_table(&table);
        lb = &peer;
    });
    la->dispatcher().set_route_table(&table);

    std::uint64_t t = 1000;
    for (int i = 0; i < 500; ++i) {
        t += 5;
        mgr_a.pump(t);
        mgr_b.pump(t);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (la->state() == LinkState::kUp && lb != nullptr) {
            break;
        }
    }
    TEST_ASSERT(la->state() == LinkState::kUp && lb != nullptr && lb->state() == LinkState::kUp,
                "managed window pair up");
    TEST_ASSERT(la->peer_route_version() == 7 && lb->peer_route_version() == 8,
                "peer generations observed");
    TEST_ASSERT(mgr_b.peer_count("auth") == 1, "old-gen manager registered new peer");
    return true;
}

bool test_manager_fanout_two_peers() {
    // Passive fan-out (L4 collector form): one passive endpoint takes two
    // active peers (different self-reported names) — each forms its own link
    // with independent dispatch (accounted per peer); one redials = replaces
    // the old link under the same name (listener re-attaches, down accounted);
    // a bad link during handshake = staging drop + visible handshake_failures
    // count. The endpoint-name ≠ peer-name resolution difference is covered too.
    RouteTable table = make_dispatch_table();

    LinkManagerConfig mp;
    mp.self_name = "collector";
    mp.route_version = 7;
    LinkManager mpassive(mp);

    LinkManagerConfig ma = mp;
    ma.self_name = "app_a";
    LinkManagerConfig mb = mp;
    mb.self_name = "app_b";
    LinkManager m_a(ma), m_b(mb);

    EndpointConfig pp;
    pp.name = "apps";  // local listening key (≠ peer self-reported name; resolution looks up peer names directly)
    pp.host = "127.0.0.1";
    pp.role = EndpointRole::kPassive;
    TEST_ASSERT(mpassive.add_endpoint(pp), "passive endpoint bound");

    EndpointConfig pa;
    pa.name = "collector";
    pa.host = "127.0.0.1";
    pa.port = mpassive.endpoint_port("apps");
    TEST_ASSERT(pa.port != 0, "ephemeral port observed");
    TEST_ASSERT(m_a.add_endpoint(pa), "app_a endpoint added");
    TEST_ASSERT(m_b.add_endpoint(pa), "app_b endpoint added");

    std::vector<std::string> up_names;
    std::vector<std::string> down_names;
    InterServerLink* p_a = nullptr;
    InterServerLink* p_b = nullptr;
    int a_installs = 0;  // reconnect replacement count (pointer identity cannot tell old from new — heap addresses get reused)
    RxLog rx_a, rx_b;
    mpassive.on_up([&](const std::string& n) { up_names.push_back(n); });
    mpassive.on_down([&](const std::string& n, LinkDownReason) { down_names.push_back(n); });
    mpassive.set_peer_listener([&](InterServerLink& peer) {
        peer.dispatcher().set_route_table(&table);
        peer.dispatcher().allow_domain("internal");
        RxLog& sink = (peer.peer_name() == "app_a") ? rx_a : rx_b;
        peer.dispatcher().set_handler(901, sink.handler());
        if (peer.peer_name() == "app_a") {
            p_a = &peer;
            ++a_installs;
        } else {
            p_b = &peer;
        }
    });

    std::uint64_t t = 1000;
    for (int i = 0; i < 500; ++i) {
        t += 5;
        m_a.pump(t);
        m_b.pump(t);
        mpassive.pump(t);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (p_a != nullptr && p_b != nullptr) {
            break;
        }
    }
    TEST_ASSERT(p_a != nullptr && p_b != nullptr, "both peers staged in");
    TEST_ASSERT(p_a->peer_name() == "app_a" && p_b->peer_name() == "app_b",
                "peer self names recorded");
    TEST_ASSERT(up_names.size() == 2, "two up events by peer name");
    TEST_ASSERT(mpassive.peer_count("apps") == 2, "two peers in register");
    TEST_ASSERT(mpassive.link("app_a") == p_a && mpassive.link("app_b") == p_b,
                "peer-name link resolution");
    TEST_ASSERT(mpassive.link("apps") == nullptr,
                "endpoint name ambiguous at fan-out > 1");
    TEST_ASSERT(m_a.link("collector") != nullptr, "active side resolution unchanged");

    // Independent dispatch in both directions: one reliable frame each, accounted per peer.
    TEST_ASSERT(m_a.link("collector")
                        ->send(901, std::vector<std::uint8_t>{'a'}, SendClass::kReliable) ==
                    SendCode::kAccepted,
                "app_a send");
    TEST_ASSERT(m_b.link("collector")
                        ->send(901, std::vector<std::uint8_t>{'b'}, SendClass::kReliable) ==
                    SendCode::kAccepted,
                "app_b send");
    for (int i = 0; i < 200; ++i) {
        t += 5;
        m_a.pump(t);
        m_b.pump(t);
        mpassive.pump(t);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (rx_a.got.size() == 1 && rx_b.got.size() == 1) {
            break;
        }
    }
    TEST_ASSERT(rx_a.got.size() == 1 && rx_a.got[0] == "901:a", "app_a delivered to own log");
    TEST_ASSERT(rx_b.got.size() == 1 && rx_b.got[0] == "901:b", "app_b delivered to own log");

    // Replacement on redial: side A disconnects on purpose — the passive side
    // accounts the down event, and the new link is assembled again on reconnect.
    m_a.link("collector")->close();
    for (int i = 0; i < 800; ++i) {
        t += 5;
        m_a.pump(t);
        m_b.pump(t);
        mpassive.pump(t);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (a_installs >= 2 && p_a != nullptr && p_a->state() == LinkState::kUp) {
            break;
        }
    }
    TEST_ASSERT(a_installs == 2, "replacement link installed");
    TEST_ASSERT(p_a != nullptr && p_a->state() == LinkState::kUp, "reconnected peer up");
    TEST_ASSERT(mpassive.peer_count("apps") == 2, "register back to two");
    TEST_ASSERT(down_names.size() == 1 && down_names[0] == "app_a",
                "retired link down by peer name");
    TEST_ASSERT(up_names.size() == 3, "reconnect re-fired listener path");

    // Bad link during handshake: a valid frame shell with a corrupted payload
    // tail checksum → fatal (protocol level, not resync-tolerable) → staging
    // drop + visible count (no up/down accounting).
    const std::size_t downs_before = down_names.size();
    {
        TcpConnector junk;
        TEST_ASSERT(junk.start("127.0.0.1", mpassive.endpoint_port("apps"), 3000, t),
                    "junk connect started");
        TcpConnector::PumpResult r = TcpConnector::PumpResult::kInProgress;
        for (int i = 0; i < 100 && r == TcpConnector::PumpResult::kInProgress; ++i) {
            r = junk.pump(t + static_cast<std::uint64_t>(i) * 10);
        }
        TEST_ASSERT(r == TcpConnector::PumpResult::kConnected, "junk connected");
        auto transport = junk.take_transport();
        std::vector<std::uint8_t> bad_frame;
        append_frame(bad_frame, 1, 0, std::vector<std::uint8_t>{'x'});
        bad_frame.back() ^= 0xFF;  // corrupt the tail checksum → fatal
        TEST_ASSERT(transport->write(bad_frame.data(), bad_frame.size()) ==
                        static_cast<int>(bad_frame.size()),
                    "corrupt frame written");
        for (int i = 0; i < 50 && mpassive.handshake_failures("apps") == 0; ++i) {
            t += 5;
            mpassive.pump(t);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));  // a bare spin outruns accept-queue delivery on macOS
        }
    }
    TEST_ASSERT(mpassive.handshake_failures("apps") == 1, "handshake failure counted");
    TEST_ASSERT(down_names.size() == downs_before, "staging drop stays out of down log");
    TEST_ASSERT(mpassive.peer_count("apps") == 2, "register untouched by staging drop");
    return true;
}

bool test_manager_fanout_same_endpoint_name() {
    // Endpoint name and peer self-reported name coincide with a link name
    // (world M1 face: endpoint "gateway", peers gateway + fleetctl dialing the
    // same endpoint): link("gateway") must disambiguate by name exactly to the
    // gateway link, and must not swallow all name-based receipts behind an
    // "endpoint name ambiguous" refusal (P4 drain-batch regression — world
    // 929/939 receipts travel this path).
    RouteTable table = make_dispatch_table();

    LinkManagerConfig mp;
    mp.self_name = "world";
    mp.route_version = 7;
    LinkManager mpassive(mp);

    LinkManagerConfig ma = mp;
    ma.self_name = "gateway";
    LinkManagerConfig mb = mp;
    mb.self_name = "fleetctl";
    LinkManager m_gw(ma), m_ops(mb);

    EndpointConfig pp;
    pp.name = "gateway";  // endpoint name = one peer's self-reported name (world M1 face form)
    pp.host = "127.0.0.1";
    pp.role = EndpointRole::kPassive;
    TEST_ASSERT(mpassive.add_endpoint(pp), "passive endpoint bound");

    EndpointConfig pa;
    pa.name = "world";
    pa.host = "127.0.0.1";
    pa.port = mpassive.endpoint_port("gateway");
    TEST_ASSERT(pa.port != 0, "ephemeral port observed");
    TEST_ASSERT(m_gw.add_endpoint(pa), "gateway endpoint added");
    TEST_ASSERT(m_ops.add_endpoint(pa), "fleetctl endpoint added");

    InterServerLink* p_gw = nullptr;
    InterServerLink* p_ops = nullptr;
    RxLog rx_gw;
    // Gateway-side dispatch face (the active endpoint link's own dispatcher —
    // the receiving face for world→gateway receipts; route table + whitelist +
    // 901 accounting)
    {
        auto& d = m_gw.link("world")->dispatcher();
        d.set_route_table(&table);
        d.allow_domain("internal");
        d.set_handler(901, rx_gw.handler());
    }
    mpassive.set_peer_listener([&](InterServerLink& peer) {
        peer.dispatcher().set_route_table(&table);
        peer.dispatcher().allow_domain("internal");
        if (peer.peer_name() == "gateway") {
            p_gw = &peer;
        } else {
            p_ops = &peer;
        }
    });

    std::uint64_t t = 1000;
    for (int i = 0; i < 500; ++i) {
        t += 5;
        m_gw.pump(t);
        m_ops.pump(t);
        mpassive.pump(t);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (p_gw != nullptr && p_ops != nullptr) {
            break;
        }
    }
    TEST_ASSERT(p_gw != nullptr && p_ops != nullptr, "both peers staged in");
    TEST_ASSERT(mpassive.link("gateway") == p_gw,
                "endpoint-name lookup disambiguated by handshake name");
    TEST_ASSERT(mpassive.link("fleetctl") == p_ops, "peer-name lookup hits directly");

    // The name-based reply path really works: one world→gateway reliable frame
    // reaches the gateway link.
    TEST_ASSERT(mpassive.link("gateway")
                        ->send(901, std::vector<std::uint8_t>{'g'}, SendClass::kReliable) ==
                    SendCode::kAccepted,
                "gateway-direction send accepted");
    for (int i = 0; i < 200; ++i) {
        t += 5;
        m_gw.pump(t);
        m_ops.pump(t);
        mpassive.pump(t);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (rx_gw.got.size() == 1) {
            break;
        }
    }
    TEST_ASSERT(rx_gw.got.size() == 1 && rx_gw.got[0] == "901:g",
                "reply reached the gateway link (not dropped as ambiguous)");
    return true;
}

#endif  // !_WIN32

}  // namespace

int main() {
    const struct {
        const char* name;
        bool (*fn)();
    } cases[] = {
        {"crc32c_vectors", test_crc32c_vectors},
        {"roundtrip", test_roundtrip},
        {"stream_split_feed", test_stream_split_feed},
        {"resync_on_bad_magic", test_resync_on_bad_magic},
        {"resync_on_header_crc_corrupt", test_resync_on_header_crc_corrupt},
        {"payload_crc_fatal", test_payload_crc_fatal},
        {"oversize_len_fatal", test_oversize_len_fatal},
        {"route_table_basics", test_route_table_basics},
        {"route_version_from_hash", test_route_version_from_hash},
        {"compat_route_versions_from_text", test_compat_route_versions_from_text},
        {"dispatcher_gates", test_dispatcher_gates},
        {"dispatcher_no_table_rejects", test_dispatcher_no_table_rejects},
        {"dispatcher_handler_error", test_dispatcher_handler_error},
        {"load_golden_route_json", test_load_golden_route_json},
        {"watermark_levels", test_watermark_levels},
        {"watermark_admit_matrix", test_watermark_admit_matrix},
        {"cut_sustainer", test_cut_sustainer},
        {"link_handshake_dispatch", test_link_handshake_dispatch},
        {"link_burst_no_loss_no_dup", test_link_burst_no_loss_no_dup},
        {"link_disconnect_detect", test_link_disconnect_detect},
        {"link_redelivery_exactly_once", test_link_redelivery_exactly_once},
        {"link_peer_restart_epoch", test_link_peer_restart_epoch},
        {"epoch_auto_mint", test_epoch_auto_mint},
        {"link_send_gates", test_link_send_gates},
        {"link_cut_sustained_down", test_link_cut_sustained_down},
        {"link_heartbeat_timeout", test_link_heartbeat_timeout},
        {"link_route_version_mismatch", test_link_route_version_mismatch},
        {"link_compat_window", test_link_compat_window},
        {"link_compat_window_edges", test_link_compat_window_edges},
        {"link_droppable_cleared_on_down", test_link_droppable_cleared_on_down},
#if !defined(_WIN32)
        {"tcp_raw_echo", test_tcp_raw_echo},
        {"tcp_connector_refused", test_tcp_connector_refused},
        {"tcp_connector_timeout", test_tcp_connector_timeout},
        {"tcp_connector_bad_host", test_tcp_connector_bad_host},
        {"tcp_link_pair_e2e", test_tcp_link_pair_e2e},
        {"manager_backoff_schedule", test_manager_backoff_schedule},
        {"manager_fleet_gate", test_manager_fleet_gate},
        {"manager_pair_e2e", test_manager_pair_e2e},
        {"manager_fanout_two_peers", test_manager_fanout_two_peers},
        {"manager_fanout_same_endpoint_name", test_manager_fanout_same_endpoint_name},
        {"manager_compat_window", test_manager_compat_window},
#endif
    };
    int failed = 0;
    for (const auto& c : cases) {
        if (!c.fn()) {
            std::cerr << "CASE FAILED: " << c.name << std::endl;
            ++failed;
        }
    }
    if (failed == 0) {
        std::cout << "LinkTests: all " << (sizeof(cases) / sizeof(cases[0])) << " cases passed"
                  << std::endl;
        return 0;
    }
    std::cout << "LinkTests: " << failed << " case(s) failed" << std::endl;
    return 1;
}
