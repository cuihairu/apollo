// Process fleet service discovery unit tests (P3-1 batch B library layer + batch C UDP transport + G-1 closeout increment ①).
//
// Coverage (skeleton contract — batch B in-memory stub transport has zero flakes; batch C loopback integration):
//   1. WirePacket: encode→decode round-trip consistency + offset table (the first 4 bytes are the magic);
//   2. Packet validation: wrong magic / wrong version / unknown op / zero component_id → whole packet dropped;
//   3. Registry: registration → visible in members; heartbeat/duplicate registration idempotently refresh last_seen;
//   4. TTL death: expire removes timed-out entries + drain_deaths reports them;
//   5. Graceful deregistration: immediate offline and not queued as a death (distinct from abnormal death semantics);
//   6. Beacon: packets go through transport, is_valid rejects invalid sends, beat increments seq;
//   7. UDP (batch C): Feed ephemeral port/idempotent open, full loopback Beacon→Registry chain,
//      guard surface (reject send before open/reject invalid endpoint/nonblocking empty receive/silently drop oversized packets);
//   8. Discovery layer (batch E): Query/Advertise wire round trip + member-surface isolation, directed broadcast
//      Query reachability, two-stage locator primitive loopback handshake (two real-broadcast cases carry an environment
//      probe: directed broadcast may not loop back — BSD stacks do not guarantee 127.255.255.255
//      loopback, as measured on the CI macOS runner — marked SKIP counts as pass; environments where it is reachable run the real assertions);
//   9. Death surface (G-1 closeout increment ①): DeathSubscribe/DeathNotify wire round trip +
//      member-surface isolation, DeathNotifier subscription table (register/refresh/expire/notification broadcast),
//      DeathListener subscription sending, death_event_from decode guards, subscription→notification
//      full loopback chain;
//  10. Fleet member driver (P3-4 closeout): FleetMember registers on the first heartbeat tick / interval throttling /
//      idempotent deregistration on stop / identity and port guards, full loopback chain.

#include "apollo/net/discovery/directory_locator.hpp"
#include "apollo/net/discovery/discovery.hpp"
#include "apollo/net/discovery/udp_transport.hpp"

#include <cstddef>
#include <cstdint>
#include <chrono>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
#else
    #include <arpa/inet.h>
    #include <sys/socket.h>
    #include <unistd.h>
#endif

#define TEST_ASSERT(cond, msg)                                                               \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            std::cerr << "FAIL: " << (msg) << " (" << __FILE__ << ":" << __LINE__ << ")"     \
                      << std::endl;                                                          \
            return false;                                                                    \
        }                                                                                    \
    } while (0)

namespace {

using namespace apollo::net::discovery;

// In-memory stub transport: captures the destination endpoint and all raw packets (wire bytes)
struct CapturingTransport : BeaconTransport {
    std::string host;
    std::uint16_t port = 0;
    std::vector<std::uint8_t> last_packet;
    int send_count = 0;

    bool send_to(const std::string& h, std::uint16_t p,
                 const std::uint8_t (&buf)[kWireSize]) override {
        host = h;
        port = p;
        last_packet.assign(buf, buf + kWireSize);
        ++send_count;
        return true;
    }
};

MemberId make_member(std::uint64_t cid, std::uint16_t port = 7000) {
    MemberId m;
    m.component_id = cid;
    m.zone_id = 1;
    m.service_port = port;
    m.seq = 0;
    return m;
}

bool test_wire_roundtrip_and_layout() {
    WirePacket p;
    p.op = Op::Heartbeat;
    p.component_id = 0x1122334455667788ull;
    p.zone_id = 3;
    p.service_port = 6001;
    p.seq = 42;

    std::uint8_t buf[kWireSize];
    p.encode_to(buf);

    TEST_ASSERT(buf[0] == 0x31 && buf[1] == 0x44 && buf[2] == 0x50 && buf[3] == 0x41,
                "magic 0x41504431 小端铺开（LSB 先行，偏移表锚点）");
    TEST_ASSERT(buf[29] == 0 && buf[30] == 0 && buf[31] == 0, "尾随 3B 保留零");

    WirePacket out;
    TEST_ASSERT(WirePacket::decode_from(buf, out), "合法报文解码成功");
    TEST_ASSERT(out.op == Op::Heartbeat && out.component_id == p.component_id &&
                    out.zone_id == p.zone_id && out.service_port == p.service_port &&
                    out.seq == p.seq,
                "解码往返字段一致");

    // Little-endian anchor: seq=42 lands in buf[25]=42
    TEST_ASSERT(buf[25] == 42 && buf[26] == 0, "seq 小端落在 offset 25");
    return true;
}

bool test_wire_rejects() {
    std::uint8_t buf[kWireSize];
    WirePacket p;
    p.component_id = 1;
    p.encode_to(buf);

    WirePacket out;
    TEST_ASSERT(WirePacket::decode_from(buf, out), "基线合法");

    buf[0] = 'X';  // Wrong magic
    TEST_ASSERT(!WirePacket::decode_from(buf, out), "错 magic 丢");
    buf[0] = 'A';

    buf[4] = 9;  // Wrong version (low byte)
    TEST_ASSERT(!WirePacket::decode_from(buf, out), "错 version 丢");
    buf[4] = 1;

    buf[6] = 99;  // Unknown op
    TEST_ASSERT(!WirePacket::decode_from(buf, out), "未知 op 丢");
    buf[6] = static_cast<std::uint8_t>(Op::Register);

    MemberId zero;
    TEST_ASSERT(!zero.is_valid(), "零 component_id 身份非法");
    return true;
}

bool test_registry_lifecycle() {
    DiscoveryRegistry reg(1000);
    TEST_ASSERT(reg.ttl_ms() == 3000, "TTL = 3 × 心跳周期");

    // Register → visible
    std::uint8_t buf[kWireSize];
    {
        WirePacket p;
        p.op = Op::Register;
        p.component_id = 100;
        p.zone_id = 1;
        p.service_port = 7000;
        p.encode_to(buf);
    }
    TEST_ASSERT(reg.on_packet(buf, 0), "注册包接受");
    TEST_ASSERT(reg.member_count() == 1, "成员可见");
    TEST_ASSERT(reg.members()[0].member.component_id == 100 &&
                    reg.members()[0].member.service_port == 7000,
                "成员身份字段还原");

    // Heartbeat refreshes last_seen (no death within TTL)
    buf[6] = static_cast<std::uint8_t>(Op::Heartbeat);
    TEST_ASSERT(reg.on_packet(buf, 1500), "心跳包接受");
    TEST_ASSERT(reg.members()[0].last_seen_ms == 1500, "心跳刷新 last_seen");

    // Duplicate registration = idempotent refresh (no new entry; port may change)
    buf[6] = static_cast<std::uint8_t>(Op::Register);
    buf[20] = 0x59; buf[21] = 0x1B;  // 7001 = 0x1B59 little-endian (port changed)
    TEST_ASSERT(reg.on_packet(buf, 2000), "重复注册接受");
    TEST_ASSERT(reg.member_count() == 1, "重复注册不新增条目");
    TEST_ASSERT(reg.members()[0].member.service_port == 7001, "刷新携带新端口");
    TEST_ASSERT(reg.members()[0].last_seen_ms == 2000, "重复注册刷新 last_seen");

    // Heartbeat from an unregistered component acts as registration (a lost first packet does not stall — Heartbeat semantics)
    {
        WirePacket p;
        p.op = Op::Heartbeat;
        p.component_id = 200;
        p.zone_id = 2;
        p.service_port = 8000;
        p.encode_to(buf);
    }
    TEST_ASSERT(reg.on_packet(buf, 2100), "未注册心跳接受");
    TEST_ASSERT(reg.member_count() == 2, "心跳兼注册生效");
    return true;
}

bool test_registry_ttl_death() {
    DiscoveryRegistry reg(1000);
    std::uint8_t buf[kWireSize];

    auto inject = [&](std::uint64_t cid, std::uint64_t at) {
        WirePacket p;
        p.op = Op::Register;
        p.component_id = cid;
        p.service_port = static_cast<std::uint16_t>(cid);
        p.encode_to(buf);
        return reg.on_packet(buf, at);
    };

    TEST_ASSERT(inject(1, 0) && inject(2, 500) && inject(3, 2500), "三个成员先后注册");

    reg.expire(3000);  // Member 1: 3000-0=3000 > 3000? No — TTL uses strict greater-than
    TEST_ASSERT(reg.drain_deaths().empty(), "3000 恰在 TTL 边界内不死（3000 > 3000 假）");
    TEST_ASSERT(reg.member_count() == 3, "边界内全活");

    reg.expire(3001);  // Member 1 (last=0) times out
    auto deaths = reg.drain_deaths();
    TEST_ASSERT(deaths.size() == 1 && deaths[0].component_id == 1, "成员 1 超时死亡入队");
    TEST_ASSERT(reg.member_count() == 2, "死者移出注册表");

    reg.expire(99999);  // All the rest time out
    deaths = reg.drain_deaths();
    TEST_ASSERT(deaths.size() == 2, "剩余成员全部超时");
    TEST_ASSERT(reg.drain_deaths().empty(), "死亡队列取空后为空（drain 语义）");
    TEST_ASSERT(reg.member_count() == 0, "注册表清空");
    return true;
}

bool test_graceful_deregister_bypasses_death_queue() {
    DiscoveryRegistry reg(1000);
    std::uint8_t buf[kWireSize];

    WirePacket p;
    p.op = Op::Register;
    p.component_id = 7;
    p.service_port = 7777;
    p.encode_to(buf);
    TEST_ASSERT(reg.on_packet(buf, 0), "注册");

    p.op = Op::Deregister;
    p.encode_to(buf);
    TEST_ASSERT(reg.on_packet(buf, 100), "注销包接受");
    TEST_ASSERT(reg.member_count() == 0, "注销即时下线");
    TEST_ASSERT(reg.drain_deaths().empty(), "优雅注销不入死亡队列（与异常死亡分立）");

    TEST_ASSERT(reg.on_packet(buf, 200), "重复注销幂等接受");
    TEST_ASSERT(reg.drain_deaths().empty(), "重复注销仍无死亡事件");

    reg.expire(999999);
    TEST_ASSERT(reg.drain_deaths().empty(), "注销后永不被 TTL 判死");
    return true;
}

bool test_beacon_sends_and_guards() {
    CapturingTransport transport;
    DiscoveryBeacon beacon(make_member(9, 9000), "127.0.0.1", 9600, transport, 1000);

    TEST_ASSERT(beacon.interval_ms() == 1000, "心跳周期语义值");
    TEST_ASSERT(beacon.register_self(), "注册发送成功");
    TEST_ASSERT(transport.send_count == 1 && transport.host == "127.0.0.1" &&
                    transport.port == 9600,
                "首包发往目录端点");

    // Identity can be restored from the first packet on the wire
    WirePacket out;
    std::uint8_t buf[kWireSize];
    std::memcpy(buf, transport.last_packet.data(), kWireSize);
    TEST_ASSERT(WirePacket::decode_from(buf, out) && out.op == Op::Register &&
                    out.component_id == 9 && out.service_port == 9000,
                "首包 wire 还原身份");

    TEST_ASSERT(beacon.beat(), "心跳发送");
    std::memcpy(buf, transport.last_packet.data(), kWireSize);
    TEST_ASSERT(WirePacket::decode_from(buf, out) && out.op == Op::Heartbeat &&
                    out.seq == 1,
                "心跳 op 且 seq 自增");

    TEST_ASSERT(beacon.deregister(), "注销发送");
    std::memcpy(buf, transport.last_packet.data(), kWireSize);
    TEST_ASSERT(WirePacket::decode_from(buf, out) && out.op == Op::Deregister,
                "注销 op 上 wire");

    // Invalid identity rejected (zero component id)
    DiscoveryBeacon bad(MemberId{}, "127.0.0.1", 9600, transport, 1000);
    TEST_ASSERT(!bad.register_self(), "零组件号拒发");
    TEST_ASSERT(transport.send_count == 3, "拒发无副作用");
    return true;
}

bool test_registry_drops_invalid_identity() {
    DiscoveryRegistry reg(1000);
    std::uint8_t buf[kWireSize];
    WirePacket p;
    p.component_id = 0;  // Zero component id
    p.service_port = 1234;
    p.encode_to(buf);
    TEST_ASSERT(!reg.on_packet(buf, 0), "零组件号注册包整包丢");
    TEST_ASSERT(reg.member_count() == 0, "注册表无副作用");
    return true;
}

// ---- Batch C: UDP transport (loopback integration) ----

// Send arbitrary-length packets directly in the test (outside the BeaconTransport 32B contract surface, needed for guard cases)
bool raw_sendto(std::uint16_t port, const char* data, std::size_t len) {
#ifdef _WIN32
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        return false;
    }
#else
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) {
        return false;
    }
#endif
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool ok = sendto(s, data, static_cast<int>(len), 0,
                           reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) ==
                    static_cast<int>(len);
#ifdef _WIN32
    closesocket(s);
#else
    ::close(s);
#endif
    return ok;
}

// Poll for packets (loopback delivery is not immediate — 2s cap to tolerate scheduling jitter)
bool poll_receive(UdpFeed& feed, std::uint8_t (&buf)[kWireSize]) {
    for (int i = 0; i < 2000; ++i) {
        if (feed.try_receive(buf)) {
            return true;
        }
#ifdef _WIN32
        Sleep(1);
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
    }
    return false;
}

// Same as above, capturing the sender endpoint (for discovery-layer cases)
bool poll_receive_with(UdpFeed& feed, std::uint8_t (&buf)[kWireSize],
                       std::string& sender_host, std::uint16_t& sender_port) {
    for (int i = 0; i < 2000; ++i) {
        if (feed.try_receive(buf, sender_host, sender_port)) {
            return true;
        }
#ifdef _WIN32
        Sleep(1);
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
    }
    return false;
}

// Directed broadcast loopback reachability probe (environment precondition for real-broadcast assertions): send one Query broadcast
// and see whether it comes back to us. BSD stacks do not guarantee loopback of 127.255.255.255 directed broadcasts
//(unreachable on the CI macOS runner as measured; reachable on the Linux deployment target) — skip in unreachable environments
// Real broadcast assertions (marked SKIP counts as pass); run normally where reachable.
bool broadcast_loopback_reachable() {
    UdpFeed feed;
    if (!feed.open(0, "0.0.0.0")) {
        return false;
    }
    UdpBeaconTransport transport;
    if (!transport.open() || !transport.enable_broadcast()) {
        return false;
    }
    if (!DirectoryLocator::send_query(transport, "127.255.255.255",
                                      feed.port(), 0, make_member(65))) {
        return false;
    }
    std::uint8_t buf[kWireSize];
    std::string sender_host;
    std::uint16_t sender_port = 0;
    return poll_receive_with(feed, buf, sender_host, sender_port);
}

bool test_udp_feed_lifecycle() {
    UdpFeed feed;
    TEST_ASSERT(feed.port() == 0 && !feed.is_open(), "未 open 端口 0");
    TEST_ASSERT(feed.open(0, "127.0.0.1"), "临时端口 bind");
    TEST_ASSERT(feed.is_open() && feed.port() != 0, "内核分配端口回读");
    const auto bound = feed.port();
    TEST_ASSERT(feed.open(0, "127.0.0.1"), "重复 open 幂等");
    TEST_ASSERT(feed.port() == bound, "幂等不改端口");
    feed.close();
    TEST_ASSERT(!feed.is_open() && feed.port() == 0, "close 复位");

    UdpFeed bad;
    TEST_ASSERT(!bad.open(0, "no.a.hostname.here"), "主机名（非点分 IPv4）拒绝");
    TEST_ASSERT(!bad.is_open(), "失败不残留句柄");
    return true;
}

bool test_udp_loopback_beacon_to_registry() {
    UdpFeed feed;
    TEST_ASSERT(feed.open(0, "127.0.0.1"), "目录端 bind");

    UdpBeaconTransport transport;
    TEST_ASSERT(transport.open(), "信标端 open");
    DiscoveryBeacon beacon(make_member(42, 4242), "127.0.0.1", feed.port(), transport, 1000);

    TEST_ASSERT(beacon.register_self(), "注册包上 wire");
    std::uint8_t buf[kWireSize];
    DiscoveryRegistry reg(1000);
    TEST_ASSERT(poll_receive(feed, buf), "loopback 收到注册包");
    TEST_ASSERT(reg.on_packet(buf, 100), "喂 Registry");
    TEST_ASSERT(reg.member_count() == 1 &&
                    reg.members()[0].member.component_id == 42 &&
                    reg.members()[0].member.service_port == 4242,
                "成员身份经 UDP 往返还原");

    TEST_ASSERT(beacon.beat(), "心跳上 wire");
    TEST_ASSERT(poll_receive(feed, buf), "收到心跳包");
    buf[6] = static_cast<std::uint8_t>(Op::Heartbeat);
    TEST_ASSERT(reg.on_packet(buf, 1100), "心跳喂 Registry");
    TEST_ASSERT(reg.members()[0].last_seen_ms == 1100, "last_seen 刷新");

    TEST_ASSERT(beacon.deregister(), "注销上 wire");
    TEST_ASSERT(poll_receive(feed, buf), "收到注销包");
    buf[6] = static_cast<std::uint8_t>(Op::Deregister);
    TEST_ASSERT(reg.on_packet(buf, 1200), "注销喂 Registry");
    TEST_ASSERT(reg.member_count() == 0 && reg.drain_deaths().empty(),
                "优雅下线且无死亡事件");
    return true;
}

bool test_udp_send_guards_and_oversize() {
    UdpFeed feed;
    TEST_ASSERT(feed.open(0, "127.0.0.1"), "目录端 bind");

    std::uint8_t buf[kWireSize];
    TEST_ASSERT(!feed.try_receive(buf), "空收非阻塞即返");

    UdpBeaconTransport closed_transport;
    TEST_ASSERT(!closed_transport.send_to("127.0.0.1", feed.port(), buf),
                "未 open 拒发");
    TEST_ASSERT(closed_transport.open(), "open");
    TEST_ASSERT(!closed_transport.send_to("no.a.hostname.here", feed.port(), buf),
                "非法端点拒发");
    TEST_ASSERT(!closed_transport.send_to("127.0.0.1", 0, buf), "零端口拒发");

    // Broadcast switch: rejected before open; idempotent set after open
    UdpBeaconTransport never_opened;
    TEST_ASSERT(!never_opened.enable_broadcast(), "未 open 开广播拒绝");
    TEST_ASSERT(closed_transport.enable_broadcast(), "open 后开广播");
    TEST_ASSERT(closed_transport.enable_broadcast(), "重复开广播幂等");

    // Oversized packet (33B) silently dropped without corrupting subsequent valid packets
    char garbage[kWireSize + 1] = {};
    TEST_ASSERT(raw_sendto(feed.port(), garbage, sizeof(garbage)), "超长报文已投递");
    TEST_ASSERT(!feed.try_receive(buf), "超长报文丢弃");
    TEST_ASSERT(!feed.try_receive(buf), "队列无残留");

    WirePacket p;
    p.component_id = 7;
    p.encode_to(buf);
    TEST_ASSERT(closed_transport.send_to("127.0.0.1", feed.port(), buf),
                "合法报文照发");
    TEST_ASSERT(poll_receive(feed, buf), "合法报文不受污染");
    return true;
}

// ---- Batch E: Discovery layer (Query/Advertise + broadcast bootstrap) ----

bool test_discovery_plane_ops_wire_and_registry_isolation() {
    // Wire round trip: valid Query/Advertise pass decode
    std::uint8_t buf[kWireSize];
    {
        WirePacket p;
        p.op = Op::Query;
        p.component_id = 55;
        p.service_port = 4321;  // Reply-port semantics
        p.encode_to(buf);
    }
    WirePacket out;
    TEST_ASSERT(WirePacket::decode_from(buf, out) && out.op == Op::Query &&
                    out.service_port == 4321,
                "Query wire 往返");

    {
        WirePacket p;
        p.op = Op::Advertise;
        p.component_id = kDirectoryComponentId;
        p.service_port = 9600;
        p.encode_to(buf);
    }
    TEST_ASSERT(WirePacket::decode_from(buf, out) && out.op == Op::Advertise &&
                    out.component_id == kDirectoryComponentId,
                "Advertise wire 往返");

    // Member-surface isolation: discovery-layer ops do not enter the Registry (machined routing layer splits them)
    DiscoveryRegistry reg(1000);
    TEST_ASSERT(!reg.on_packet(buf, 0), "Advertise 拒入成员面");
    TEST_ASSERT(reg.member_count() == 0, "无副作用");
    buf[6] = static_cast<std::uint8_t>(Op::Query);
    TEST_ASSERT(!reg.on_packet(buf, 0), "Query 拒入成员面");
    TEST_ASSERT(reg.drain_deaths().empty(), "死亡队列无扰动");
    return true;
}

bool test_udp_broadcast_query_reaches_directory() {
    if (!broadcast_loopback_reachable()) {
        std::cout << "SKIP: 定向广播 loopback 不可达（环境限制），跳过真广播断言"
                  << std::endl;
        return true;
    }
    UdpFeed feed;
    TEST_ASSERT(feed.open(0, "0.0.0.0"), "目录端 bind ANY（收广播前提）");

    UdpBeaconTransport transport;
    TEST_ASSERT(transport.open() && transport.enable_broadcast(), "广播发送端就绪");
    TEST_ASSERT(DirectoryLocator::send_query(transport, "127.255.255.255",
                                             feed.port(), 5432, make_member(66)),
                "Query 广播发出");
    std::uint8_t buf[kWireSize];
    std::string sender_host;
    std::uint16_t sender_port = 0;
    TEST_ASSERT(poll_receive_with(feed, buf, sender_host, sender_port),
                "广播被目录端收到");
    WirePacket out;
    TEST_ASSERT(WirePacket::decode_from(buf, out) && out.op == Op::Query &&
                    out.service_port == 5432,
                "Query 内容经广播还原（回执端口 5432）");
    TEST_ASSERT(!sender_host.empty() && sender_port != 0, "发送方端点已捕获");
    return true;
}

bool test_locator_handshake_loopback() {
    if (!broadcast_loopback_reachable()) {
        std::cout << "SKIP: 定向广播 loopback 不可达（环境限制），跳过真广播断言"
                  << std::endl;
        return true;
    }
    UdpFeed directory_feed;
    TEST_ASSERT(directory_feed.open(0, "0.0.0.0"), "目录端 bind");

    // Requester: broadcast Query (reply port = its own ephemeral feed)
    UdpFeed reply_feed;
    TEST_ASSERT(reply_feed.open(0, "0.0.0.0"), "请求方回执 feed");
    UdpBeaconTransport transport;
    TEST_ASSERT(transport.open() && transport.enable_broadcast(), "请求方广播就绪");
    TEST_ASSERT(DirectoryLocator::send_query(transport, "127.255.255.255",
                                             directory_feed.port(),
                                             reply_feed.port(), make_member(77)),
                "Query 广播");

    // Directory side plays machined: receive Query → Advertise reply to the reply port
    std::uint8_t buf[kWireSize];
    std::string sender_host;
    std::uint16_t sender_port = 0;
    TEST_ASSERT(poll_receive_with(directory_feed, buf, sender_host, sender_port),
                "目录端收到 Query");
    WirePacket q;
    TEST_ASSERT(WirePacket::decode_from(buf, q) && q.op == Op::Query, "op=Query");
    UdpBeaconTransport reply_transport;
    TEST_ASSERT(reply_transport.open(), "目录回执面 open");
    {
        WirePacket adv;
        adv.op = Op::Advertise;
        adv.component_id = kDirectoryComponentId;
        adv.service_port = directory_feed.port();
        std::uint8_t abuf[kWireSize];
        adv.encode_to(abuf);
        TEST_ASSERT(reply_transport.send_to(sender_host, q.service_port, abuf),
                    "Advertise 回执发出");
    }

    // Requester converges via collect_reply
    DirectoryEndpoint ep;
    TEST_ASSERT(DirectoryLocator::collect_reply(reply_feed, 2000, ep),
                "collect_reply 命中");
    TEST_ASSERT(ep.port == directory_feed.port(), "目录端口经 Advertise 还原");
    TEST_ASSERT(ep.is_valid(), "端点有效");
    return true;
}

// ---- G-1 closeout increment ①: cross-process death event reporting ----

bool test_death_plane_wire() {
    // DeathSubscribe wire round trip (component = subscriber, service_port = listening port)
    std::uint8_t buf[kWireSize];
    {
        WirePacket p;
        p.op = Op::DeathSubscribe;
        p.component_id = kLoginDirectoryComponentId;
        p.service_port = 9601;
        p.encode_to(buf);
    }
    WirePacket out;
    TEST_ASSERT(WirePacket::decode_from(buf, out) &&
                    out.op == Op::DeathSubscribe &&
                    out.component_id == kLoginDirectoryComponentId &&
                    out.service_port == 9601,
                "DeathSubscribe wire 往返");

    // DeathNotify wire round trip: reserved0 = kind, seq = exit_code
    {
        WirePacket p;
        p.op = Op::DeathNotify;
        p.component_id = 0xDEADull;
        p.zone_id = 3;
        p.service_port = 7000;
        p.reserved0 = static_cast<std::uint8_t>(DeathKind::ChildDied);
        p.seq = 1;  // exit_code
        p.encode_to(buf);
    }
    DeathEvent death;
    TEST_ASSERT(WirePacket::decode_from(buf, out) && out.op == Op::DeathNotify,
                "DeathNotify 解码通过");
    TEST_ASSERT(death_event_from(out, death), "DeathEvent 还原");
    TEST_ASSERT(death.member.component_id == 0xDEADull && death.member.zone_id == 3 &&
                    death.member.service_port == 7000 &&
                    death.kind == DeathKind::ChildDied && death.exit_code == 1,
                "DeathEvent 字段（身份/kind/exit_code）");

    // Unknown ops still drop the whole packet (new ops do not relax unknown-op validation)
    buf[6] = 8;
    TEST_ASSERT(!WirePacket::decode_from(buf, out), "未知 op 8 仍丢");
    return true;
}

bool test_registry_isolates_death_plane() {
    DiscoveryRegistry reg(1000);
    std::uint8_t buf[kWireSize];
    WirePacket p;
    p.op = Op::DeathSubscribe;
    p.component_id = kLoginDirectoryComponentId;
    p.service_port = 9601;
    p.encode_to(buf);
    TEST_ASSERT(!reg.on_packet(buf, 0), "DeathSubscribe 拒入成员面");
    buf[6] = static_cast<std::uint8_t>(Op::DeathNotify);
    TEST_ASSERT(!reg.on_packet(buf, 0), "DeathNotify 拒入成员面");
    TEST_ASSERT(reg.member_count() == 0, "成员面无副作用");
    TEST_ASSERT(reg.drain_deaths().empty(), "死亡队列无扰动");
    return true;
}

bool test_death_notifier_subscribers() {
    CapturingTransport transport;
    DeathNotifier notifier(transport, 1000);
    TEST_ASSERT(notifier.ttl_ms() == 3000, "订阅者 TTL = 3 × 周期");
    TEST_ASSERT(notifier.subscriber_count() == 0, "初始无订阅者");

    // Guards: zero component id / zero port rejected
    TEST_ASSERT(!notifier.on_subscribe(0, 9601, "127.0.0.1", 0), "零组件号拒");
    TEST_ASSERT(!notifier.on_subscribe(2, 0, "127.0.0.1", 0), "零端口拒");
    TEST_ASSERT(notifier.subscriber_count() == 0, "拒绝无副作用");

    // New subscription (true) + refresh (false, endpoint may move)
    TEST_ASSERT(notifier.on_subscribe(kLoginDirectoryComponentId, 9601, "127.0.0.1", 100),
                "新订阅");
    TEST_ASSERT(notifier.subscriber_count() == 1, "订阅入表");
    TEST_ASSERT(!notifier.on_subscribe(kLoginDirectoryComponentId, 9602, "127.0.0.1", 200),
                "重复订阅 = 刷新");
    TEST_ASSERT(notifier.subscriber_count() == 1, "刷新不新增条目");

    // Subscriber expiry (TTL backstop — stop pushing after subscriber death)
    notifier.expire(999999);
    TEST_ASSERT(notifier.subscriber_count() == 0, "超期订阅者移出");

    // notify with no subscribers returns true and sends nothing
    MemberId dead = make_member(42, 7000);
    transport.send_count = 0;
    TEST_ASSERT(notifier.notify(dead, DeathKind::TtlExpired, 0) && transport.send_count == 0,
                "无订阅者 notify true 且零发送");

    // Two-subscriber notification broadcast: one packet per endpoint, each packet decodes back to a DeathEvent
    TEST_ASSERT(notifier.on_subscribe(2, 9601, "127.0.0.1", 100), "订阅 A");
    TEST_ASSERT(notifier.on_subscribe(3, 9602, "10.0.0.5", 150), "订阅 B");
    transport.send_count = 0;
    TEST_ASSERT(notifier.notify(dead, DeathKind::ChildDied, 129),
                "通知广播发送成功");
    TEST_ASSERT(transport.send_count == 2, "每订阅者一包");

    DeathEvent death;
    WirePacket out;
    std::uint8_t buf[kWireSize];
    std::memcpy(buf, transport.last_packet.data(), kWireSize);
    TEST_ASSERT(WirePacket::decode_from(buf, out), "通知报文解码");
    TEST_ASSERT(death_event_from(out, death) &&
                    death.member.component_id == 42 &&
                    death.kind == DeathKind::ChildDied && death.exit_code == 129,
                "通知报文还原 DeathEvent（kind/exit_code）");

    // Invalid deceased identity rejected
    TEST_ASSERT(!notifier.notify(MemberId{}, DeathKind::ChildDied, 0),
                "零组件号死者拒发");
    return true;
}

bool test_death_listener_subscribe_wire() {
    CapturingTransport transport;
    MemberId self;
    self.component_id = kLoginDirectoryComponentId;
    self.service_port = 9601;
    DeathListener listener(self, "127.0.0.1", 9600, transport);

    TEST_ASSERT(listener.self().component_id == kLoginDirectoryComponentId, "身份保留");
    TEST_ASSERT(listener.subscribe(), "订阅发送成功");
    TEST_ASSERT(transport.host == "127.0.0.1" && transport.port == 9600,
                "发往目录端点");
    WirePacket out;
    std::uint8_t buf[kWireSize];
    std::memcpy(buf, transport.last_packet.data(), kWireSize);
    TEST_ASSERT(WirePacket::decode_from(buf, out) &&
                    out.op == Op::DeathSubscribe &&
                    out.component_id == kLoginDirectoryComponentId &&
                    out.service_port == 9601,
                "订阅报文 wire 还原（op/component/监听端口）");

    // Zero component id identity rejected
    DeathListener bad(MemberId{}, "127.0.0.1", 9600, transport);
    TEST_ASSERT(!bad.subscribe(), "零组件号拒发");
    TEST_ASSERT(transport.send_count == 1, "拒发无副作用");
    return true;
}

bool test_death_event_decode_guards() {
    std::uint8_t buf[kWireSize];
    DeathEvent death;

    // Non-death-notification op rejected
    WirePacket p;
    p.op = Op::Heartbeat;
    p.component_id = 5;
    p.encode_to(buf);
    TEST_ASSERT(!death_event_from(p, death), "非 DeathNotify op 拒绝");

    // Zero component id for the deceased rejected
    p.op = Op::DeathNotify;
    p.component_id = 0;
    p.reserved0 = static_cast<std::uint8_t>(DeathKind::TtlExpired);
    p.encode_to(buf);
    TEST_ASSERT(!death_event_from(p, death), "零组件号死者拒绝");

    // Out-of-range kind rejected
    p.component_id = 5;
    p.reserved0 = 99;
    p.encode_to(buf);
    TEST_ASSERT(!death_event_from(p, death), "kind 越界拒绝");

    // GaveUp passes as valid (exit_code 0)
    p.reserved0 = static_cast<std::uint8_t>(DeathKind::GaveUp);
    p.seq = 0;
    p.encode_to(buf);
    TEST_ASSERT(death_event_from(p, death) && death.kind == DeathKind::GaveUp &&
                    death.exit_code == 0 && death.is_valid(),
                "GaveUp 合法通过");
    return true;
}

bool test_udp_death_loopback() {
    // machined side: subscription receive feed + notification reply surface
    UdpFeed notifier_feed;
    TEST_ASSERT(notifier_feed.open(0, "127.0.0.1"), "machined 订阅面 bind");
    UdpBeaconTransport notify_transport;
    TEST_ASSERT(notify_transport.open(), "machined 通知面 open");
    DeathNotifier notifier(notify_transport, 1000);

    // manager side: death listener feed (ephemeral port) + subscription sending
    UdpFeed death_feed;
    TEST_ASSERT(death_feed.open(0, "127.0.0.1"), "manager 监听 feed bind");
    UdpBeaconTransport sub_transport;
    TEST_ASSERT(sub_transport.open(), "manager 订阅面 open");
    MemberId self;
    self.component_id = kLoginDirectoryComponentId;
    self.service_port = death_feed.port();
    DeathListener listener(self, "127.0.0.1", notifier_feed.port(), sub_transport);
    TEST_ASSERT(listener.subscribe(), "订阅上 wire");

    // machined receives subscription (capturing sender endpoint) → registers
    std::uint8_t buf[kWireSize];
    std::string sender_host;
    std::uint16_t sender_port = 0;
    TEST_ASSERT(poll_receive_with(notifier_feed, buf, sender_host, sender_port),
                "machined 收到订阅");
    WirePacket p;
    TEST_ASSERT(WirePacket::decode_from(buf, p) && p.op == Op::DeathSubscribe,
                "订阅报文还原");
    TEST_ASSERT(notifier.on_subscribe(p.component_id, p.service_port, sender_host, 100),
                "订阅注册（新订阅者）");

    // Notification broadcast → manager feed receives → decodes
    MemberId dead = make_member(42, 7000);
    TEST_ASSERT(notifier.notify(dead, DeathKind::ChildDied, 129), "通知发出");
    TEST_ASSERT(poll_receive_with(death_feed, buf, sender_host, sender_port),
                "manager 收到死亡通知");
    TEST_ASSERT(WirePacket::decode_from(buf, p) && p.op == Op::DeathNotify,
                "通知报文还原");
    DeathEvent death;
    TEST_ASSERT(death_event_from(p, death) &&
                    death.member.component_id == 42 &&
                    death.kind == DeathKind::ChildDied && death.exit_code == 129,
                "死亡事件跨 UDP 全链还原");
    return true;
}

// ---- P3-4 closeout: fleet member driver (application shell registration seam) ----

// Application shell driver contract: first tick is a heartbeat (Heartbeat for an unregistered component means registration, per directory semantics),
// throttle by interval, idempotent graceful deregistration on stop, and total silence for invalid identity or zero directory port.
bool test_fleet_member_driver_lifecycle() {
    CapturingTransport transport;

    // Invalid identity: tick/stop stay silent, no garbage on the wire
    {
        FleetMember bad(MemberId{}, "127.0.0.1", 9600, transport, 1000);
        bad.tick(0);
        bad.tick(5000);
        bad.stop();
        TEST_ASSERT(transport.send_count == 0, "零组件号身份全静默");
        TEST_ASSERT(!bad.registered(), "未注册语义");
    }

    // Zero directory port (standalone run, fleet disabled): likewise fully silent
    {
        FleetMember off(make_member(42, 9004), "127.0.0.1", 0, transport, 1000);
        off.tick(0);
        off.stop();
        TEST_ASSERT(transport.send_count == 0, "端口零全静默");
    }

    // Normal lifecycle: first heartbeat tick registers → throttled within interval → next tick sends again → stop deregisters
    {
        FleetMember m(make_member(42, 9004), "127.0.0.1", 9600, transport, 1000);
        TEST_ASSERT(!m.registered(), "构造后未上 wire");

        // Stub stores a vector while decode_from takes a fixed-size array — copy to a stack buffer before decoding
        auto last_op = [&](WirePacket& p) {
            std::uint8_t raw[kWireSize];
            std::memcpy(raw, transport.last_packet.data(), kWireSize);
            return WirePacket::decode_from(raw, p);
        };

        m.tick(100);
        TEST_ASSERT(transport.send_count == 1 && m.registered(), "首拍立发");
        WirePacket p;
        TEST_ASSERT(last_op(p) && p.op == Op::Heartbeat &&
                        p.component_id == 42 && p.service_port == 9004,
                    "首包=心跳（未注册视作注册）且身份随包");

        m.tick(600);
        TEST_ASSERT(transport.send_count == 1, "interval 内节流不发");

        m.tick(1100);
        TEST_ASSERT(transport.send_count == 2, "到拍再发");
        TEST_ASSERT(last_op(p) && p.op == Op::Heartbeat, "后续包仍为心跳");

        m.stop();
        TEST_ASSERT(transport.send_count == 3 && !m.registered(), "stop 注销一次");
        TEST_ASSERT(last_op(p) && p.op == Op::Deregister, "注销包上 wire");

        m.stop();
        m.tick(5000);
        TEST_ASSERT(transport.send_count == 3, "stop 后终态：注销幂等、tick 不复活");
    }
    return true;
}

// Full loopback chain: FleetMember over real UDP → Feed → Registry, heartbeat registration, refresh,
// graceful exit with no death event — the same path the application shell will take.
bool test_fleet_member_loopback() {
    UdpFeed feed;
    TEST_ASSERT(feed.open(0, "127.0.0.1"), "目录端 bind");

    UdpBeaconTransport transport;
    TEST_ASSERT(transport.open(), "信标端 open");
    FleetMember m(make_member(43, 9101), "127.0.0.1", feed.port(), transport, 1000);

    std::uint8_t buf[kWireSize];
    DiscoveryRegistry reg(1000);

    m.tick(100);
    TEST_ASSERT(poll_receive(feed, buf), "loopback 收到首拍心跳");
    TEST_ASSERT(reg.on_packet(buf, 100), "喂 Registry");
    TEST_ASSERT(reg.member_count() == 1 &&
                    reg.members()[0].member.component_id == 43 &&
                    reg.members()[0].member.service_port == 9101,
                "心跳包完成注册（成员身份还原）");

    m.tick(1100);
    TEST_ASSERT(poll_receive(feed, buf), "收到刷新心跳");
    TEST_ASSERT(reg.on_packet(buf, 1100), "心跳喂 Registry");
    TEST_ASSERT(reg.members()[0].last_seen_ms == 1100, "last_seen 刷新");

    m.stop();
    TEST_ASSERT(poll_receive(feed, buf), "收到注销包");
    TEST_ASSERT(reg.on_packet(buf, 1200), "注销喂 Registry");
    TEST_ASSERT(reg.member_count() == 0 && reg.drain_deaths().empty(),
                "优雅下线且无死亡事件");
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
        {"wire_roundtrip_and_layout", test_wire_roundtrip_and_layout},
        {"wire_rejects", test_wire_rejects},
        {"registry_lifecycle", test_registry_lifecycle},
        {"registry_ttl_death", test_registry_ttl_death},
        {"graceful_deregister_bypasses_death_queue", test_graceful_deregister_bypasses_death_queue},
        {"beacon_sends_and_guards", test_beacon_sends_and_guards},
        {"registry_drops_invalid_identity", test_registry_drops_invalid_identity},
        {"udp_feed_lifecycle", test_udp_feed_lifecycle},
        {"udp_loopback_beacon_to_registry", test_udp_loopback_beacon_to_registry},
        {"udp_send_guards_and_oversize", test_udp_send_guards_and_oversize},
        {"discovery_plane_ops_wire_and_registry_isolation",
         test_discovery_plane_ops_wire_and_registry_isolation},
        {"udp_broadcast_query_reaches_directory", test_udp_broadcast_query_reaches_directory},
        {"locator_handshake_loopback", test_locator_handshake_loopback},
        {"death_plane_wire", test_death_plane_wire},
        {"registry_isolates_death_plane", test_registry_isolates_death_plane},
        {"death_notifier_subscribers", test_death_notifier_subscribers},
        {"death_listener_subscribe_wire", test_death_listener_subscribe_wire},
        {"death_event_decode_guards", test_death_event_decode_guards},
        {"udp_death_loopback", test_udp_death_loopback},
        {"fleet_member_driver_lifecycle", test_fleet_member_driver_lifecycle},
        {"fleet_member_loopback", test_fleet_member_loopback},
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

    std::cout << "DiscoveryTests: " << passed << " passed, " << failed << " failed" << std::endl;
    return failed == 0 ? 0 : 1;
}
