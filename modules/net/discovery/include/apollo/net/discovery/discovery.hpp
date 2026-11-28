#pragma once

// Process formation service discovery skeleton (G-1, net-abstraction §7 P3
// precursor design; the library layer of improvement-plan P3-1. The daemon
// code identifier `Machined` is already the finalized term-contract v1.0
// §1.3 name — 2026-10-07 erratum: batch B/C's note that "machined is not
// entered into §0-2" was a misreading of the contract (§1.3 explicitly
// lists the daemon row and §2's forbidden table has no machined), so the
// process shell has no naming blocker).
//
// Two shapes (BW bwmachined/machine_guard precedent, taking the skeleton
// only, not the whole family):
//   - DiscoveryBeacon   process side: the packet producer — register +
//     periodic heartbeat + graceful deregister;
//   - DiscoveryRegistry directory side: registry + heartbeat TTL death
//     detection + death event queue (the baseappmgr-domain consumer-side
//     interface — the skeleton counterpart of the BW registerDeathListener
//     precedent).
//
// Transport split: this file only defines wire packets and both-side behavior
// semantics, no sockets — the Beacon sends via the BeaconTransport interface
// (tests inject an in-memory stub), the Registry receives bytes via
// on_packet. The UDP transport library pieces (UdpBeaconTransport/UdpFeed)
// live in udp_transport.hpp (batch C); daemon shell = Machined main-loop
// wiring. Packets are fixed single-packet length and carry full identity —
// no connection state, and loss is naturally healed by the next heartbeat
// (eventual consistency: §7 says the topology is small and changes are
// low-frequency, so daemon + broadcast suffices).
//
// Concurrency discipline: Registry::on_packet/expire/members and all Beacon
// methods require the caller to drive single-threaded (directory side = the
// daemon main loop; process side = the formation event polling source) —
// the same shape as the process-to-process extension of the control channel
// (§7: formation events enter each process's polling source as control
// events). In the skeleton phase no internal threads are spawned and no clock
// is depended on — time is injected by the caller (now_ms).

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace apollo::net::discovery {

// ---- wire message constants (wire discipline: fixed 32B single packet) ----

inline constexpr std::uint32_t kWireMagic = 0x41504431u;  // "APD1"
inline constexpr std::uint16_t kWireVersion = 1;
inline constexpr std::size_t kWireSize = 32;

enum class Op : std::uint8_t {
    Register = 1,   // register (re-registration = refresh, idempotent)
    Heartbeat = 2,  // heartbeat (an unregistered component counts as registered — first-packet loss does not stall)
    Deregister = 3, // graceful deregister
    Query = 4,      // broadcast query "who is the directory" (beyond the member face — the discovery layer, §7 UDP broadcast)
    Advertise = 5,  // directory reply (unicast reply port; service_port = the directory's packet-receive port)
    DeathSubscribe = 6, // manager → machined: register a death listener (BW
                        // registerDeathListener precedent; service_port =
                        // listen feed port; periodic resend = subscription
                        // refresh, idempotent)
    DeathNotify = 7,    // machined → subscriber: death event report (G-1
                        // formation event across processes — component
                        // triple = the dead one's identity)
};

// Reserved component numbers (machined itself is not on the formation
// table): 1 = directory (Advertise), 2 = baseappmgr (DeathSubscribe)
inline constexpr std::uint64_t kDirectoryComponentId = 1;
inline constexpr std::uint64_t kLoginDirectoryComponentId = 2;

// Death kinds (the reserved0 byte of DeathNotify; the seq byte is reused as
// exit_code — supervision-plane deaths carry an exit code, TTL deaths always
// 0 with no exit code)
enum class DeathKind : std::uint8_t {
    TtlExpired = 0, // formation member heartbeat timeout (directory-plane TTL death)
    ChildDied = 1,  // supervision-plane child exit (waitpid reaps it)
    GaveUp = 2,     // supervision-plane restart over limit, gave up
};

// Formation member identity (G-1 component triple + heartbeat sequence)
struct MemberId {
    std::uint64_t component_id = 0;  // component number unique within the formation (0 = invalid)
    std::uint32_t zone_id = 0;       // host domain (topology grouping; 0 = ungrouped)
    std::uint16_t service_port = 0;  // the component's service port (consumers dial in)
    std::uint32_t seq = 0;           // packet sequence (observability only; not part of liveness decision)

    [[nodiscard]] bool is_valid() const noexcept {
        return component_id != 0;
    }

    [[nodiscard]] bool operator==(const MemberId&) const noexcept = default;
};

// Fixed-length wire packet (32B: magic 4 | version 2 | op 1 | reserved 1 | component_id 8
// | zone_id 4 | service_port 2 | reserved 3 | seq 4 | trailing 3 bytes kept
// zero — offsets sum to 29, the last 3B always zero as extension headroom).
// Per-field encode/decode (host order ↔ wire little-endian), not memcpy of
// the struct — prevents alignment/endianness drift.
//
// op-specific field semantics (G-1 closing batch: death events reported across processes):
//   - DeathSubscribe: component_id = subscriber component number
//     (kLoginDirectoryComponentId), service_port = subscriber's death-listen
//     feed port (the notification return endpoint = sender address + this
//     port); periodic resend = refresh (idempotent), and it expires and
//     stops pushing if not refreshed past TTL.
//   - DeathNotify: component triple = the dead one's identity (component_id
//     must be non-zero); reserved0 = DeathKind; seq = exit_code (ChildDied
//     carries an exit code, the rest 0).
struct WirePacket {
    std::uint32_t magic = kWireMagic;
    std::uint16_t version = kWireVersion;
    Op op = Op::Register;
    std::uint8_t reserved0 = 0;
    std::uint64_t component_id = 0;
    std::uint32_t zone_id = 0;
    std::uint16_t service_port = 0;
    std::uint8_t reserved1[3] = {};
    std::uint32_t seq = 0;  // last field (offset 25..28; 29..31 trailing zeros reserved)

    void encode_to(std::uint8_t (&buf)[kWireSize]) const noexcept;
    [[nodiscard]] static bool decode_from(const std::uint8_t (&buf)[kWireSize],
                                          WirePacket& out) noexcept;
};

// send side (process-side dependency inversion: the UDP implementation ships
// with the process-shell batch; tests inject a capture stub)
class BeaconTransport {
public:
    virtual ~BeaconTransport() = default;
    // send one encoded wire packet to the directory endpoint; false =
    // send failed (the Beacon throws)
    virtual bool send_to(const std::string& host, std::uint16_t port,
                         const std::uint8_t (&buf)[kWireSize]) = 0;
};

// registry entry (directory-side view)
struct RegistryEntry {
    MemberId member;
    std::uint64_t last_seen_ms = 0;
};

// ---- DiscoveryBeacon: process-side beacon ----

class DiscoveryBeacon {
public:
    // interval_ms is the heartbeat-period semantic value (the caller drives
    // beat() per period); transport must be injected (no default socket
    // implementation in the skeleton phase), and the caller keeps it alive
    DiscoveryBeacon(MemberId self, std::string directory_host,
                    std::uint16_t directory_port, BeaconTransport& transport,
                    std::uint32_t interval_ms = 1000);

    [[nodiscard]] bool register_self();  // first-packet registration; false = transport failure
    [[nodiscard]] bool beat();           // single heartbeat (seq increments); false = transport failure
    [[nodiscard]] bool deregister();     // graceful deregister (the TTL backstop still covers a lost deregister packet)

    [[nodiscard]] const MemberId& self() const noexcept {
        return self_;
    }
    [[nodiscard]] std::uint32_t interval_ms() const noexcept {
        return interval_ms_;
    }

private:
    [[nodiscard]] bool send(Op op);

    MemberId self_;
    std::string directory_host_;
    std::uint16_t directory_port_ = 0;
    BeaconTransport* transport_ = nullptr;
    std::uint32_t interval_ms_ = 1000;
    std::uint32_t seq_ = 0;
};

// ---- FleetMember: application-shell registration driver (P3-4 closing batch) ----
//
// The application-shell driver seam for DiscoveryBeacon: collapses "join the
// formation + periodic heartbeat + shutdown deregister" into the two beats of
// tick()/stop() — the process main loop calls tick() per beat, and the exit
// path calls stop(). Send semantics align with the wire contract: the first
// beat is a heartbeat (Heartbeat on an unregistered component = registration —
// the directory-side semantics, first-packet loss does not stall); afterwards
// it resends only when ≥ interval_ms since the last **successful** send (when
// the application beats faster than the directory heartbeat period the wire
// is not refreshed; on send failure the next beat retries and does not
// swallow the failure into the throttle window). stop() is idempotent and
// terminal (after deregister, tick does not revive — the exit path does not
// loop back; a failed deregister send can be retried by calling stop() again).
// Invalid identity (zero component number) or zero directory port (running
// single-machine with formation off) makes every call a no-op — a
// misconfigured process puts no junk on the wire, and standalone running does
// not depend on the formation.
class FleetMember {
public:
    FleetMember(MemberId self, std::string directory_host,
                std::uint16_t directory_port, BeaconTransport& transport,
                std::uint32_t interval_ms = 1000);

    // main loop calls per beat: the first beat fires a heartbeat immediately,
    // then throttled by interval_ms
    void tick(std::uint64_t now_ms);

    // graceful deregister (idempotent; deregisters only once, after at least
    // one packet has been sent)
    void stop();

    // whether it is on the formation (has been on the wire and not
    // deregistered)
    [[nodiscard]] bool registered() const noexcept { return on_wire_; }

private:
    DiscoveryBeacon beacon_;
    std::uint16_t directory_port_ = 0;
    std::uint32_t interval_ms_ = 1000;
    std::uint64_t last_sent_ms_ = 0;
    bool sent_once_ = false;
    bool stopped_ = false;
    bool on_wire_ = false;
};

// ---- DiscoveryRegistry: directory-side registry ----

class DiscoveryRegistry {
public:
    // death-judgment TTL = kDeathTtlFactor × heartbeat period (losing 2 packets
    // does not kill, losing 3 judges death)
    static constexpr std::uint32_t kDeathTtlFactor = 3;

    explicit DiscoveryRegistry(std::uint32_t heartbeat_interval_ms = 1000);

    // packet receive side: handle one wire packet. now_ms is injected by the
    // caller (directory clock).
    // returns false = packet dropped (magic/version mismatch, invalid
    // identity, unknown op, or the op belongs to the discovery layer
    // Query/Advertise — the member face and the discovery face are separate,
    // with the machined routing layer splitting them)
    [[nodiscard]] bool on_packet(const std::uint8_t (&buf)[kWireSize],
                                 std::uint64_t now_ms);

    // TTL scan: timed-out members are removed and queued as deaths (the
    // caller feeds the clock per period)
    void expire(std::uint64_t now_ms);

    [[nodiscard]] std::vector<RegistryEntry> members() const;  // live member table
    [[nodiscard]] std::size_t member_count() const noexcept;
    [[nodiscard]] std::uint32_t ttl_ms() const noexcept;
    [[nodiscard]] std::vector<MemberId> drain_deaths();  // death-event
                                                         // consumption (bw
                                                         // deathListener face)

private:
    std::vector<RegistryEntry> entries_;
    std::vector<MemberId> deaths_;
    std::uint32_t interval_ms_ = 1000;
};

// ---- death events across processes (G-1 closing batch increment 1: machined
// death events → the manager-domain consumer; the skeleton counterpart of
// §7's "the manager registers a death listener with machined") ----
//
// The two death-event sources merge (machined side): directory-plane TTL
// death (Registry::drain_deaths) + supervision-plane child death (Supervisor
// Died/GivenUp, those declared with a component number in the roster go on
// the wire). Consumer side (manager side): DeathSubscribe registration +
// periodic refresh → DeathFeed receives packets and decodes DeathEvent.
// Transport injection follows the same discipline as Beacon — the machined
// side reuses the Advertise reply face, and tests inject a capture stub; the
// notices are OneWay UDP unicast, and loss is backstopped by subscription
// refresh + the next event/reconciliation (§7: event loss is the transport
// layer's retransmission business, eventual consistency in the skeleton
// phase).

// Death event (consumer-side view — the decoded form of the DeathNotify packet)
struct DeathEvent {
    MemberId member;          // the dead one's identity (component_id must be non-zero)
    DeathKind kind = DeathKind::TtlExpired;
    std::uint32_t exit_code = 0;  // ChildDied exit code; the other kinds always 0

    [[nodiscard]] bool is_valid() const noexcept {
        return member.is_valid();
    }
};

// DeathNotify packet → DeathEvent (op is not a death notice / the dead one's
// component number is zero / kind out of range returns false — the caller
// drops the whole packet)
[[nodiscard]] bool death_event_from(const WirePacket& packet, DeathEvent& out);

// machined side: death-listen subscription table + notification forwarding
// (single-threaded drive, the caller feeds the clock).
// Refresh-period constraint: subscriber TTL = kDeathTtlFactor × the machined
// heartbeat period, while the subscriber's (manager) refresh cadence is its
// own — the refresh period must be < TTL (default 1s refresh × TTL=3×interval
// → a machined interval ≥ 500ms is the safe zone; going over merely degrades
// to re-subscription, semantics undamaged).
class DeathNotifier {
public:
    // transport injection (reusing the BeaconTransport 32B send contract — the
    // machined side also sends on the Advertise reply face); subscriber TTL =
    // kDeathTtlFactor × period (the same death discipline as the member face:
    // a dead subscriber stops receiving pushes; refresh-period constraint in
    // the class comment)
    DeathNotifier(BeaconTransport& transport,
                  std::uint32_t heartbeat_interval_ms = 1000);

    // subscribe register/refresh (idempotent): component_id zero /
    // service_port zero → rejected.
    // host = sender endpoint (captured on the receive face), notification
    // return = host:service_port.
    // returns whether it is a new subscriber (refresh returns false — caller
    // log de-noising).
    [[nodiscard]] bool on_subscribe(std::uint64_t component_id,
                                    std::uint16_t service_port,
                                    const std::string& host,
                                    std::uint64_t now_ms);

    // TTL scan: expired subscribers are removed (the caller feeds the clock
    // per period)
    void expire(std::uint64_t now_ms);

    // death notifications broadcast to all registered subscribers. Returns
    // false = there are subscribers but all sends failed; no subscribers
    // returns true (nothing to do is not a failure)
    [[nodiscard]] bool notify(const MemberId& dead, DeathKind kind,
                              std::uint32_t exit_code);

    [[nodiscard]] std::size_t subscriber_count() const noexcept;
    [[nodiscard]] std::uint32_t ttl_ms() const noexcept;

private:
    struct Subscriber {
        std::uint64_t component_id = 0;
        std::string host;
        std::uint16_t port = 0;
        std::uint64_t last_seen_ms = 0;
    };

    BeaconTransport* transport_ = nullptr;
    std::uint32_t interval_ms_ = 1000;
    std::vector<Subscriber> subscribers_;
};

// baseappmgr-domain consumer: the death-listen registration end (same shape
// as DiscoveryBeacon — identity + directory endpoint + injected transport;
// subscribe() sends DeathSubscribe, and self.service_port carries the listen
// feed port). The receive face belongs to the caller (UdpFeed polling +
// death_event_from decoding).
class DeathListener {
public:
    DeathListener(MemberId self, std::string directory_host,
                  std::uint16_t directory_port, BeaconTransport& transport);

    // send the subscribe (the idempotent refresh semantics live on the
    // machined side); false = invalid identity / transport failure
    [[nodiscard]] bool subscribe();

    [[nodiscard]] const MemberId& self() const noexcept {
        return self_;
    }

private:
    MemberId self_;
    std::string directory_host_;
    std::uint16_t directory_port_ = 0;
    BeaconTransport* transport_ = nullptr;
};

} // namespace apollo::net::discovery
